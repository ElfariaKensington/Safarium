#import <Metal/Metal.h>
#include "toolbar_glass_backing.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {

namespace {

class MetalTextureSurface final : public lg::NativeImageSurface {
public:
    explicit MetalTextureSurface(id<MTLTexture> tex) : tex_(tex) {}
    void* metalTexture() const override { return (__bridge void*)tex_; }
    bool serializedOnRendererQueue() const override { return true; }
    bool sampleMeaningful() const override { return tex_ != nil; }
private:
    id<MTLTexture> tex_ = nil;
};

id<MTLTexture> makePrivateTexture(id<MTLDevice> dev, MTLPixelFormat fmt, int w, int h, bool renderTarget = false) {
    if (!dev || w <= 0 || h <= 0) return nil;
    MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                    width:(NSUInteger)w
                                                                                   height:(NSUInteger)h
                                                                                mipmapped:NO];
    desc.usage = renderTarget ? (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)
                              : MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:desc];
}

struct StripUniforms {
    uint32_t maskLo;
    uint32_t maskHi;
    int32_t  dyPx;
    int32_t  dxPx;
    int32_t  stripH;
    int32_t  texW;
    int32_t  texH;
    int32_t  validRows;
    int32_t  enableMotionGate;
    int32_t  mode;        // 0 = scroll shift (2D dxPx/dyPx), 1 = restore from pinch snapshot
    int32_t  srcOffsetY;
    int32_t  copyRows;
};

static NSString* const kStripShiftMetalSource = @R"METAL(
#include <metal_stdlib>
using namespace metal;

struct StripUniforms {
    uint32_t maskLo;
    uint32_t maskHi;
    int32_t  dyPx;
    int32_t  dxPx;
    int32_t  stripH;
    int32_t  texW;
    int32_t  texH;
    int32_t  validRows;
    int32_t  enableMotionGate;
    int32_t  mode;
    int32_t  srcOffsetY;
    int32_t  copyRows;
};

struct VOut {
    float4 pos [[position]];
};

vertex VOut strip_vert(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VOut o;
    o.pos = float4(p[vid], 0.0, 1.0);
    return o;
}

inline bool maskBit(uint32_t lo, uint32_t hi, int col) {
    int c = clamp(col, 0, 63);
    return (c < 32) ? (((lo >> uint(c)) & 1u) != 0u) : (((hi >> uint(c - 32)) & 1u) != 0u);
}

inline float domFixedWeight(uint32_t lo, uint32_t hi, float px, int texW) {
    if (lo == 0u && hi == 0u) return 0.0;
    if (lo == 0xFFFFFFFFu && hi == 0xFFFFFFFFu) return 1.0;
    float u = (px + 0.5) / max(1.0, float(texW));
    float f = u * 64.0;
    int col = clamp(int(floor(f)), 0, 63);
    bool cur = maskBit(lo, hi, col);
    float frac = f - floor(f);
    float colWidthPx = max(1.0, float(texW) / 64.0);
    float edgeFrac = clamp(4.0 / colWidthPx, 0.05, 0.35);
    float w = cur ? 1.0 : 0.0;
    if (frac < edgeFrac && col > 0) {
        bool prev = maskBit(lo, hi, col - 1);
        if (prev != cur) {
            float t = smoothstep(0.0, edgeFrac, frac);
            w = mix(prev ? 1.0 : 0.0, w, 0.5 + 0.5 * t);
        }
    } else if (frac > 1.0 - edgeFrac && col < 63) {
        bool next = maskBit(lo, hi, col + 1);
        if (next != cur) {
            float t = smoothstep(1.0 - edgeFrac, 1.0, frac);
            w = mix(w, next ? 1.0 : 0.0, 0.5 * t);
        }
    }
    return w;
}

inline bool columnStationaryGPU(texture2d<float> preScroll,
                                texture2d<float> liveTex,
                                int px, int dyPx, int texW, int texH) {
    if (dyPx < 6 || dyPx > texH / 2) return false;
    // Confirm liveTex actually scrolled in the page body before gating any column.
    float bodyDiff = 0.0;
    int yA = clamp((texH * 45) / 100, 0, texH - 1);
    int yB = clamp((texH * 68) / 100, 0, texH - 1);
    for (int i = 0; i < 4; ++i) {
        int bx = clamp((texW * (20 + i * 20)) / 100, 0, texW - 1);
        float3 a0 = preScroll.read(uint2(bx, yA)).rgb;
        float3 a1 = liveTex.read(uint2(bx, yA)).rgb;
        float3 b0 = preScroll.read(uint2(bx, yB)).rgb;
        float3 b1 = liveTex.read(uint2(bx, yB)).rgb;
        bodyDiff = max(bodyDiff, max(length(a1 - a0), length(b1 - b0)));
    }
    if (bodyDiff < 0.03) return false;

    float maxSameErr = 0.0;
    float maxShiftErr = 0.0;
    int samples = 0;
    int maxProbeY = min(44, texH - dyPx - 1);
    for (int r = 4; r <= maxProbeY; r += 8) {
        float3 pSame  = preScroll.read(uint2(px, r)).rgb;
        float3 pShift = preScroll.read(uint2(px, r + dyPx)).rgb;
        float3 lCur   = liveTex.read(uint2(px, r)).rgb;
        maxSameErr  = max(maxSameErr, length(lCur - pSame));
        maxShiftErr = max(maxShiftErr, length(lCur - pShift));
        samples++;
    }
    if (samples < 3) return false;
    return (maxSameErr < 0.025) && (maxShiftErr > 0.14);
}

inline float4 sampleHorizClamped(texture2d<float> tex, int sx, int sy, int texW, int maxClampPx) {
    if (sx < -maxClampPx || sx >= texW + maxClampPx) return float4(0.0);
    return tex.read(uint2(clamp(sx, 0, texW - 1), sy));
}

fragment float4 strip_shift_frag(VOut in [[stage_in]],
                                 constant StripUniforms& u [[buffer(0)]],
                                 texture2d<float> srcStrip  [[texture(0)]],
                                 texture2d<float> preScroll [[texture(1)]],
                                 texture2d<float> liveTex   [[texture(2)]]) {
    int px = int(in.pos.x);
    int py = int(in.pos.y);
    if (px < 0 || px >= u.texW || py < 0 || py >= u.stripH) return float4(0.0);

    if (u.mode == 1) {
        int splitY = u.stripH - u.copyRows;
        if (py < splitY) return float4(0.0);
        int srcY = u.srcOffsetY + (py - splitY);
        if (srcY < 0 || srcY >= u.texH) return float4(0.0);
        float fw = domFixedWeight(u.maskLo, u.maskHi, float(px), u.texW);
        if (fw >= 0.999) return float4(0.0);
        return preScroll.read(uint2(px, srcY)) * (1.0 - fw);
    }

    int sx = px + u.dxPx;

    if (u.dyPx > 0) {
        int copyRows = (u.dyPx < u.stripH) ? min(u.dyPx, u.texH) : u.stripH;
        int splitY = u.stripH - copyRows;
        if (py < splitY) {
            int sy = py + u.dyPx;
            if (sy >= u.stripH - u.validRows && sy < u.stripH) {
                return sampleHorizClamped(srcStrip, sx, sy, u.texW, 32);
            }
            return float4(0.0);
        }
        int srcY = (u.dyPx < u.stripH) ? (py - splitY) : (u.dyPx - u.stripH + py);
        if (srcY < 0 || srcY >= u.texH) return float4(0.0);
        float fw = domFixedWeight(u.maskLo, u.maskHi, float(px), u.texW);
        if (fw >= 0.999) return float4(0.0);
        if (u.enableMotionGate != 0 && abs(u.dxPx) <= 4 && fw < 0.5 &&
            columnStationaryGPU(preScroll, liveTex, px, u.dyPx, u.texW, u.texH)) {
            return float4(0.0);
        }
        return sampleHorizClamped(preScroll, sx, srcY, u.texW, 32) * (1.0 - fw);
    }

    if (u.dyPx < 0) {
        int k = -u.dyPx;
        if (py < k) return float4(0.0);
        int sy = py - k;
        if (sy < u.stripH - u.validRows || sy >= u.stripH) return float4(0.0);
        return sampleHorizClamped(srcStrip, sx, sy, u.texW, 32);
    }

    // Pure horizontal pan (dyPx == 0, dxPx != 0): preserve validRows cleanly.
    if (py >= u.stripH - u.validRows && py < u.stripH) {
        return sampleHorizClamped(srcStrip, sx, py, u.texW, 32);
    }
    return float4(0.0);
}
)METAL";

id<MTLRenderPipelineState> getStripShiftPipeline(id<MTLDevice> dev, MTLPixelFormat fmt) {
    if (!dev) return nil;
    static id<MTLDevice> cachedDev = nil;
    static id<MTLLibrary> cachedLib = nil;
    static MTLPixelFormat cachedFmt = MTLPixelFormatInvalid;
    static id<MTLRenderPipelineState> cachedPipe = nil;
    if (cachedDev == dev && cachedFmt == fmt && cachedPipe) return cachedPipe;
    if (cachedDev != dev || !cachedLib) {
        NSError* err = nil;
        cachedLib = [dev newLibraryWithSource:kStripShiftMetalSource options:nil error:&err];
        cachedDev = dev;
        cachedPipe = nil;
        cachedFmt = MTLPixelFormatInvalid;
        if (!cachedLib) return nil;
    }
    MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = [cachedLib newFunctionWithName:@"strip_vert"];
    desc.fragmentFunction = [cachedLib newFunctionWithName:@"strip_shift_frag"];
    desc.colorAttachments[0].pixelFormat = fmt;
    desc.colorAttachments[0].blendingEnabled = NO;
    NSError* pipeErr = nil;
    cachedPipe = [dev newRenderPipelineStateWithDescriptor:desc error:&pipeErr];
    cachedFmt = cachedPipe ? fmt : MTLPixelFormatInvalid;
    return cachedPipe;
}

void runStripPass(id<MTLCommandBuffer> cb,
                  id<MTLRenderPipelineState> pipe,
                  id<MTLTexture> dstStrip,
                  id<MTLTexture> srcStrip,
                  id<MTLTexture> preScroll,
                  id<MTLTexture> liveTex,
                  const StripUniforms& u) {
    if (!cb || !pipe || !dstStrip || !srcStrip || !preScroll || !liveTex) return;
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dstStrip;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) return;
    [enc setRenderPipelineState:pipe];
    [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
    [enc setFragmentTexture:srcStrip atIndex:0];
    [enc setFragmentTexture:preScroll atIndex:1];
    [enc setFragmentTexture:liveTex atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

void blitRegion(id<MTLBlitCommandEncoder> blit,
                id<MTLTexture> src, int srcX, int srcY,
                id<MTLTexture> dst, int dstX, int dstY,
                int copyW, int copyH) {
    if (!blit || !src || !dst || copyW <= 0 || copyH <= 0) return;
    if (src.pixelFormat != dst.pixelFormat) return;
    const int sw = (int)src.width, sh = (int)src.height;
    const int dw = (int)dst.width, dh = (int)dst.height;
    if (srcX < 0 || srcY < 0 || dstX < 0 || dstY < 0) return;
    if (srcX + copyW > sw || srcY + copyH > sh) return;
    if (dstX + copyW > dw || dstY + copyH > dh) return;
    [blit copyFromTexture:src
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake((NSUInteger)srcX, (NSUInteger)srcY, 0)
               sourceSize:MTLSizeMake((NSUInteger)copyW, (NSUInteger)copyH, 1)
                toTexture:dst
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake((NSUInteger)dstX, (NSUInteger)dstY, 0)];
}

id<MTLTexture> metalTextureOf(const lg::Image& img) {
    if (!img || !img.hasNativeSurface()) return nil;
    auto surf = img.nativeSurface();
    if (!surf) return nil;
    return (__bridge id<MTLTexture>)surf->metalTexture();
}

} // namespace

struct ToolbarGlassBacking::Impl {
    uint64_t slotId = 0;
    uint64_t navRevision = 0;
    int zoomPercent = 100;
    int texW = 0;
    int texH = 0;
    int stripH = 0;
    MTLPixelFormat pixelFormat = MTLPixelFormatBGRA8Unorm;

    // Ping-pong GPU scroll strip storing up to (webR.y + 160pt) of rows above viewport.
    id<MTLTexture> stripA = nil;
    id<MTLTexture> stripB = nil;
    int activeStrip = 0; // 0 = stripA, 1 = stripB
    lg::Image stripImage;
    int validRows = 0;

    // 2-slot GPU frame history to absorb 1-frame async lag between CEF paint and viewport IPC.
    id<MTLTexture> currFrameTex = nil;
    id<MTLTexture> prevFrameTex = nil;
    uint64_t currFrameRev = 0;
    bool hasCurrFrame = false;
    bool hasPrevFrame = false;
    bool unconsumedPaintArrived = false;
    bool expectMatchingPaint = false;

    float lastVx = 0.f;
    float lastVy = 0.f;
    float lastScale = 1.f;
    float lastPpc = 2.f;

    // GPU pinch-to-zoom snapshot (scrollStrip_above + liveFrame) for zero-stall zoomed reflection.
    id<MTLTexture> snapTex = nil;
    lg::Image snapImage;
    bool snapValid = false;
    int snapW = 0;
    int snapH = 0;
    float snapOriginX = 0.f;
    float snapOriginY = 0.f;
    float snapScale = 1.f;
    float snapPpc = 2.f;

    id<MTLTexture> activeStripTex() const { return activeStrip == 0 ? stripA : stripB; }
    id<MTLTexture> scratchStripTex() const { return activeStrip == 0 ? stripB : stripA; }

    void refreshStripImage() {
        id<MTLTexture> tex = activeStripTex();
        if (!tex) {
            stripImage = {};
            return;
        }
        stripImage.updateNativeSurface(texW, stripH, std::make_shared<MetalTextureSurface>(tex));
    }

    void clearSnap() {
        snapTex = nil;
        snapImage = {};
        snapValid = false;
        snapW = snapH = 0;
    }

    void clearAll() {
        slotId = navRevision = 0;
        zoomPercent = 100;
        texW = texH = stripH = 0;
        stripA = stripB = nil;
        activeStrip = 0;
        stripImage = {};
        validRows = 0;
        currFrameTex = prevFrameTex = nil;
        currFrameRev = 0;
        hasCurrFrame = hasPrevFrame = false;
        unconsumedPaintArrived = expectMatchingPaint = false;
        lastVx = lastVy = 0.f;
        lastScale = 1.f;
        lastPpc = 2.f;
        clearSnap();
    }

    bool ensureTargets(id<MTLDevice> dev, MTLPixelFormat fmt, int w, int h, int wantStripH) {
        if (!dev || w <= 0 || h <= 0 || wantStripH <= 0) return false;
        if (stripA && stripB && currFrameTex && prevFrameTex &&
            texW == w && texH == h && stripH == wantStripH && pixelFormat == fmt) {
            return true;
        }
        pixelFormat = fmt;
        texW = w;
        texH = h;
        stripH = wantStripH;
        stripA = makePrivateTexture(dev, fmt, w, wantStripH, true);
        stripB = makePrivateTexture(dev, fmt, w, wantStripH, true);
        currFrameTex = makePrivateTexture(dev, fmt, w, h, false);
        prevFrameTex = makePrivateTexture(dev, fmt, w, h, false);
        activeStrip = 0;
        validRows = 0;
        currFrameRev = 0;
        hasCurrFrame = hasPrevFrame = false;
        unconsumedPaintArrived = expectMatchingPaint = false;
        refreshStripImage();
        return stripA && stripB && currFrameTex && prevFrameTex;
    }

    void capturePinchSnapshot(id<MTLDevice> dev,
                              id<MTLCommandQueue> queue,
                              id<MTLTexture> liveTex,
                              int w, int h,
                              const ToolbarGlassBacking::FrameParams& params,
                              float ppc,
                              float curScale) {
        if (!dev || !queue || !liveTex || w <= 0 || h <= 0) return;

        // Choose best unscaled frame source (prefer liveTex if its dimensions match).
        id<MTLTexture> frameSrc = ((int)liveTex.width == w && (int)liveTex.height == h) ? liveTex : nil;
        if (!frameSrc && hasCurrFrame && currFrameTex) frameSrc = currFrameTex;
        if (!frameSrc) return;

        const MTLPixelFormat fmt = frameSrc.pixelFormat;
        const bool canUseStrip = (slotId == params.slotId && navRevision == params.navRevision &&
                                  zoomPercent == params.zoomPercent && texW == w &&
                                  stripH > 0 && validRows > 0 && activeStripTex() != nil &&
                                  activeStripTex().pixelFormat == fmt &&
                                  std::fabs(lastScale - curScale) < 0.02f);
        const int maxByDoc = std::max(0, (int)std::lround(params.viewport.y * curScale * ppc));
        const int above = canUseStrip ? std::clamp(std::min(validRows, maxByDoc), 0, stripH) : 0;
        const int totalH = above + h;
        if (totalH <= 0 || totalH > 16384) return;

        id<MTLTexture> tex = makePrivateTexture(dev, fmt, w, totalH);
        if (!tex) return;

        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (!cb) return;
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (above > 0) {
                blitRegion(blit, activeStripTex(), 0, stripH - above, tex, 0, 0, w, above);
            }
            blitRegion(blit, frameSrc, 0, 0, tex, 0, above, w, h);
            [blit endEncoding];
            [cb commit];
        }

        snapTex = tex;
        snapW = w;
        snapH = totalH;
        snapOriginX = params.viewport.x;
        snapOriginY = params.viewport.y - float(above) / std::max(0.01f, curScale * ppc);
        snapScale = curScale;
        snapPpc = ppc;
        snapImage = lg::Image::fromNativeSurface(w, totalH, std::make_shared<MetalTextureSurface>(tex));
        snapValid = bool(snapImage);
    }

    // When returning from pinch zoom to 1.0x, restore scrollStrip from the 1.0x pinch snapshot
    // so there is zero blink or empty toolbar strip on release, respecting fixedTopMask.
    void restoreStripFromSnap(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                              const ToolbarGlassBacking::FrameParams& params, float ppc) {
        if (!dev || !queue || !snapValid || !snapTex || snapScale > 1.005f || !activeStripTex()) return;
        if (snapW != texW || snapTex.pixelFormat != activeStripTex().pixelFormat) return;
        if (std::fabs(params.viewport.x - snapOriginX) > 2.f) return;

        const uint64_t fixedMask = params.viewport.fixedTopMask;
        if (fixedMask == ~0ULL) {
            validRows = 0;
            lastVx = params.viewport.x;
            lastVy = params.viewport.y;
            lastScale = 1.f;
            return;
        }

        const float snapPxPerCss = snapPpc * snapScale;
        const int yEnd = (int)std::lround((params.viewport.y - snapOriginY) * snapPxPerCss);
        if (yEnd <= 0 || yEnd > snapH) return;
        const int copyH = std::min({stripH, yEnd, (int)std::lround(std::max(0.f, params.viewport.y) * ppc)});
        if (copyH <= 0) return;

        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (!cb) return;
            id<MTLRenderPipelineState> pipe = getStripShiftPipeline(dev, pixelFormat);
            if (fixedMask != 0 && pipe && scratchStripTex()) {
                StripUniforms u{};
                u.maskLo = uint32_t(fixedMask & 0xFFFFFFFFULL);
                u.maskHi = uint32_t(fixedMask >> 32);
                u.stripH = stripH;
                u.texW = texW;
                u.texH = snapH;
                u.mode = 1;
                u.srcOffsetY = yEnd - copyH;
                u.copyRows = copyH;
                runStripPass(cb, pipe, scratchStripTex(), activeStripTex(), snapTex, snapTex, u);
                activeStrip = 1 - activeStrip;
            } else {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                blitRegion(blit, snapTex, 0, yEnd - copyH, activeStripTex(), 0, stripH - copyH, texW, copyH);
                [blit endEncoding];
            }
            [cb commit];
        }
        validRows = copyH;
        lastVx = params.viewport.x;
        lastVy = params.viewport.y;
        lastScale = 1.f;
        refreshStripImage();
    }
};

ToolbarGlassBacking::ToolbarGlassBacking() : impl_(std::make_unique<Impl>()) {}
ToolbarGlassBacking::~ToolbarGlassBacking() = default;

void ToolbarGlassBacking::reset() {
    impl_->clearAll();
}

void ToolbarGlassBacking::beginPinch(const lg::Image& liveFrame, const FrameParams& params) {
    if (!liveFrame || liveFrame.width() <= 0 || liveFrame.height() <= 0) return;
    id<MTLDevice> dev = (__bridge id<MTLDevice>)lg::sharedMetalDeviceHandle();
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)lg::sharedMetalCommandQueueHandle();
    id<MTLTexture> liveTex = metalTextureOf(liveFrame);
    if (!dev || !queue || !liveTex) return;

    auto& s = *impl_;
    const int w = (int)liveTex.width;
    const int h = (int)liveTex.height;
    const float dpr = std::max(1.f, params.pixelScale);
    const float ppc = params.viewport.height > 1.f ? float(h) / params.viewport.height : dpr;
    const float curScale = std::max(1.f, params.viewport.scale);

    // If we already hold a 1.0x snapshot for this exact document & viewport, keep it
    // if it still contains the current zoomed viewport region.
    if (s.snapValid && s.slotId == params.slotId && s.navRevision == params.navRevision &&
        s.zoomPercent == params.zoomPercent && s.snapW == w && s.snapScale <= 1.005f) {
        const float cssW = (float(w) / ppc) / curScale;
        const float cssBarH = (params.webR.y / std::max(1.f, params.webR.h)) * (float(h) / ppc) / curScale;
        const float snapPxPerCss = s.snapPpc * s.snapScale;
        const float sx0 = (params.viewport.x - s.snapOriginX) * snapPxPerCss;
        const float sx1 = (params.viewport.x + cssW - s.snapOriginX) * snapPxPerCss;
        const float sy0 = (std::max(0.f, params.viewport.y - cssBarH) - s.snapOriginY) * snapPxPerCss;
        const float sy1 = (params.viewport.y - s.snapOriginY) * snapPxPerCss;
        if (sx0 >= -2.f && sx1 <= float(s.snapW) + 2.f && sy0 >= -2.f && sy1 <= float(s.snapH) + 2.f) {
            return;
        }
    }

    s.capturePinchSnapshot(dev, queue, liveTex, w, h, params, ppc, curScale);
    s.slotId = params.slotId;
    s.navRevision = params.navRevision;
    s.zoomPercent = params.zoomPercent;
}

void ToolbarGlassBacking::updateAndDraw(const lg::Image& liveFrame, const FrameParams& params, lg::DrawList& out) {
    if (!liveFrame || !params.underToolbar || params.webR.y <= 1.f || params.overshootScale < 0.995f) return;

    id<MTLDevice> dev = (__bridge id<MTLDevice>)lg::sharedMetalDeviceHandle();
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)lg::sharedMetalCommandQueueHandle();
    id<MTLTexture> liveTex = metalTextureOf(liveFrame);
    if (!dev || !queue || !liveTex) return;

    auto& s = *impl_;
    const int w = (int)liveTex.width;
    const int h = (int)liveTex.height;
    if (w <= 0 || h <= 0) return;

    const float dpr = std::max(1.f, params.pixelScale);
    const float ppc = params.viewport.height > 1.f ? float(h) / params.viewport.height : dpr;
    const float scale = std::max(1.f, params.viewport.scale);
    const int wantStripH = std::clamp((int)std::ceil((params.webR.y + 640.f) * dpr), 32, 2048);

    const bool contextChanged = (s.slotId != params.slotId ||
                                 s.navRevision != params.navRevision ||
                                 s.zoomPercent != params.zoomPercent ||
                                 s.texW != w || s.texH != h ||
                                 s.stripH != wantStripH ||
                                 s.pixelFormat != liveTex.pixelFormat);
    if (contextChanged) {
        s.clearAll();
        s.slotId = params.slotId;
        s.navRevision = params.navRevision;
        s.zoomPercent = params.zoomPercent;
        if (!s.ensureTargets(dev, liveTex.pixelFormat, w, h, wantStripH)) return;
        s.lastVx = params.viewport.x;
        s.lastVy = params.viewport.y;
        s.lastScale = scale;
        s.lastPpc = ppc;
    }

    // Lazily capture a pinch snapshot if zoomed without an explicit beginPinch (e.g. smart zoom or restored state).
    if (scale > 1.005f && !s.snapValid) {
        s.capturePinchSnapshot(dev, queue, liveTex, w, h, params, ppc, scale);
    }

    // Update GPU scroll strip & 2-slot frame history in a single command buffer.
    const bool frameRevChanged = (!s.hasCurrFrame || liveFrame.revision() != s.currFrameRev);
    const bool scaleSteady = std::fabs(scale - s.lastScale) < 0.01f;
    const float pxPerCss = std::max(0.01f, scale * ppc);

    int dxPx = 0;
    int dyPx = 0;
    if (!scaleSteady) {
        s.validRows = 0;
        s.lastScale = scale;
        s.lastVx = params.viewport.x;
        s.lastVy = params.viewport.y;
        s.lastPpc = ppc;
    } else {
        dxPx = (int)std::lround((params.viewport.x - s.lastVx) * pxPerCss);
        dyPx = (int)std::lround((params.viewport.y - s.lastVy) * pxPerCss);
        if (std::abs(dxPx) >= w) {
            s.validRows = 0;
            dxPx = 0;
            dyPx = 0;
            s.lastVx = params.viewport.x;
            s.lastVy = params.viewport.y;
        }
    }

    const bool needStripShift = (dyPx != 0 || (dxPx != 0 && s.validRows > 0));
    // While actively pinching or changing scale, the toolbar samples snapImage directly;
    // skip the full-frame currFrameTex GPU blit on every pinch frame and re-seed once settled.
    const bool needFrameCopy = frameRevChanged && !params.pinching && scaleSteady;
    if ((params.pinching || !scaleSteady) && frameRevChanged) {
        s.hasCurrFrame = false;
        s.hasPrevFrame = false;
        s.unconsumedPaintArrived = false;
        s.expectMatchingPaint = false;
    }
    if (needStripShift || needFrameCopy) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (cb) {
                const uint64_t fixedMask = params.viewport.fixedTopMask;
                id<MTLRenderPipelineState> pipe = needStripShift ? getStripShiftPipeline(dev, s.pixelFormat) : nil;

                if (dyPx > 0) {
                    // Pick the exact pre-scroll frame across all 3 async IPC/paint orderings:
                    //  - Ordering 1 (paint arrived 1 frame before telemetry): unconsumedPaintArrived -> prevFrameTex
                    //  - Ordering 2 (telemetry arrived 1 frame before paint): !frameRevChanged && !unconsumed -> currFrameTex
                    //  - Ordering 3 (same frame): frameRevChanged -> currFrameTex
                    const bool paintAheadOfTelemetry = (!frameRevChanged && s.unconsumedPaintArrived && s.hasPrevFrame);
                    id<MTLTexture> preScroll = paintAheadOfTelemetry
                        ? s.prevFrameTex
                        : (s.hasCurrFrame ? s.currFrameTex : liveTex);
                    if (paintAheadOfTelemetry) {
                        s.unconsumedPaintArrived = false;
                    } else if (!frameRevChanged) {
                        s.expectMatchingPaint = true;
                    } else {
                        s.unconsumedPaintArrived = false;
                        s.expectMatchingPaint = false;
                    }

                    if (fixedMask == ~0ULL && s.validRows == 0) {
                        // Full-width fixed/pinned header with empty strip: keep strip empty (clean chromeColor).
                        s.validRows = 0;
                    } else if (dyPx <= h && pipe) {
                        id<MTLTexture> srcStrip = s.activeStripTex();
                        id<MTLTexture> dstStrip = s.scratchStripTex();
                        if (dyPx >= s.stripH && fixedMask == ~0ULL) {
                            s.validRows = 0;
                        } else {
                            StripUniforms u{};
                            u.maskLo = uint32_t(fixedMask & 0xFFFFFFFFULL);
                            u.maskHi = uint32_t(fixedMask >> 32);
                            u.dyPx = dyPx;
                            u.dxPx = dxPx;
                            u.stripH = s.stripH;
                            u.texW = w;
                            u.texH = h;
                            u.validRows = s.validRows;
                            u.enableMotionGate = (dyPx >= 6 && dyPx <= h / 2 && preScroll != liveTex) ? 1 : 0;
                            u.mode = 0;
                            runStripPass(cb, pipe, dstStrip, srcStrip, preScroll, liveTex, u);
                            s.activeStrip = 1 - s.activeStrip;
                            if (dyPx < s.stripH) {
                                s.validRows = std::min(s.stripH, s.validRows + std::min(dyPx, h));
                            } else {
                                s.validRows = s.stripH;
                            }
                        }
                    } else {
                        s.validRows = 0;
                    }
                    s.lastVx += float(dxPx) / pxPerCss;
                    s.lastVy += float(dyPx) / pxPerCss;
                    s.refreshStripImage();
                } else if (dyPx < 0) {
                    const int k = -dyPx;
                    if (k < s.stripH && s.validRows > k && pipe) {
                        id<MTLTexture> srcStrip = s.activeStripTex();
                        id<MTLTexture> dstStrip = s.scratchStripTex();
                        StripUniforms u{};
                        u.dyPx = dyPx;
                        u.dxPx = dxPx;
                        u.stripH = s.stripH;
                        u.texW = w;
                        u.texH = h;
                        u.validRows = s.validRows;
                        u.mode = 0;
                        runStripPass(cb, pipe, dstStrip, srcStrip, liveTex, liveTex, u);
                        s.activeStrip = 1 - s.activeStrip;
                        s.validRows -= k;
                        s.refreshStripImage();
                    } else {
                        s.validRows = 0;
                    }
                    s.lastVx += float(dxPx) / pxPerCss;
                    s.lastVy += float(dyPx) / pxPerCss;
                } else if (dxPx != 0 && s.validRows > 0 && pipe) {
                    id<MTLTexture> srcStrip = s.activeStripTex();
                    id<MTLTexture> dstStrip = s.scratchStripTex();
                    StripUniforms u{};
                    u.dyPx = 0;
                    u.dxPx = dxPx;
                    u.stripH = s.stripH;
                    u.texW = w;
                    u.texH = h;
                    u.validRows = s.validRows;
                    u.mode = 0;
                    runStripPass(cb, pipe, dstStrip, srcStrip, liveTex, liveTex, u);
                    s.activeStrip = 1 - s.activeStrip;
                    s.lastVx += float(dxPx) / pxPerCss;
                    s.refreshStripImage();
                } else if (dxPx != 0) {
                    s.lastVx = params.viewport.x;
                }

                if (needFrameCopy) {
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                    // Rotate currFrameTex -> prevFrameTex before copying new liveTex.
                    if (s.hasCurrFrame) {
                        std::swap(s.prevFrameTex, s.currFrameTex);
                        s.hasPrevFrame = true;
                    }
                    blitRegion(blit, liveTex, 0, 0, s.currFrameTex, 0, 0, w, h);
                    s.hasCurrFrame = true;
                    s.currFrameRev = liveFrame.revision();
                    if (dyPx == 0) {
                        if (s.expectMatchingPaint) {
                            s.expectMatchingPaint = false;
                            s.unconsumedPaintArrived = false;
                        } else if (s.hasPrevFrame) {
                            s.unconsumedPaintArrived = true;
                        }
                    }
                    [blit endEncoding];
                }

                [cb commit];
            }
        }
    }

    // Clamp validRows to exact document scroll extent so scrollY=0 never shows stale pixels.
    const int maxDocRows = std::max(0, (int)std::lround(params.viewport.y * scale * ppc));
    s.validRows = std::min(s.validRows, maxDocRows);

    // If pinch zoom returned cleanly to 1.0x, restore scrollStrip from the 1.0x snapshot and release it.
    if (scale <= 1.002f && !params.pinching && s.snapValid) {
        s.restoreStripFromSnap(dev, queue, params, ppc);
        s.clearSnap();
    }

    const float seamY = params.webR.y + params.shiftY;
    if (seamY <= 0.5f) return;

    lg::ImageStyle st;
    st.layer = lg::ImageLayer::Backdrop;
    st.scale = lg::ImageScale::Stretch;
    st.opacity = 1.f;
    st.clipRect = {params.webR.x, 0.f, params.webR.w, std::min(seamY, params.webR.y)};

    const bool logZoom = (std::getenv("SAFARIUM_LOG_ZOOM_BACKING") != nullptr);
    const int needPx = std::clamp((int)std::ceil(params.webR.y * dpr), 1, s.stripH);
    const int availPx = std::min(s.validRows, needPx);

    // 1. Steady zoomed scrolling with a complete native-resolution strip: prefer crisp live strip
    //    (eliminates resolution jump and boundary strobe when scrolling past snapTex's height!).
    if (scale > 1.005f && !params.pinching && scaleSteady && availPx >= needPx && s.stripImage) {
        if (logZoom) {
            fprintf(stderr, "[ZoomBacking] STRIP_Z scale=%.3f vx=%.1f vy=%.1f dxPx=%d dyPx=%d validRows=%d\n",
                    scale, params.viewport.x, params.viewport.y, dxPx, dyPx, s.validRows);
        }
        const float visPt = float(availPx) / dpr;
        st.source = {0.f, float(s.stripH - availPx), float(w), float(availPx)};
        out.drawImage(s.stripImage, {params.webR.x, seamY - visPt, params.webR.w, visPt}, st);
        return;
    }

    // 2. Active pinch-to-zoom OR fallback when zoomed strip is below full toolbar height:
    //    sample seamlessly out of the GPU pinch snapshot whenever it covers the toolbar strip.
    if ((scale > 1.005f || params.pinching) && s.snapValid && s.snapImage && s.snapW > 0 && s.snapH > 0) {
        const float cssW = (float(w) / ppc) / scale;
        const float cssBarH = (params.webR.y / std::max(1.f, params.webR.h)) * (float(h) / ppc) / scale;
        const float snapPxPerCss = s.snapPpc * s.snapScale;
        const float srcX0 = (params.viewport.x - s.snapOriginX) * snapPxPerCss;
        const float srcX1 = (params.viewport.x + cssW - s.snapOriginX) * snapPxPerCss;
        const float srcY0 = (params.viewport.y - cssBarH - s.snapOriginY) * snapPxPerCss;
        const float srcY1 = (params.viewport.y - s.snapOriginY) * snapPxPerCss;

        // Never pull rows from above document top (css_y < 0).
        const float docTopInSnap = std::max(0.f, -s.snapOriginY * snapPxPerCss);
        const float ix0 = std::clamp(srcX0, 0.f, float(s.snapW));
        const float ix1 = std::clamp(srcX1, 0.f, float(s.snapW));
        const float iy0 = std::clamp(std::max(srcY0, docTopInSnap), 0.f, float(s.snapH));
        const float iy1 = std::clamp(srcY1, 0.f, float(s.snapH));

        const float spanX = srcX1 - srcX0;
        const float spanY = srcY1 - srcY0;
        const bool snapCoversBottom = (srcY1 <= float(s.snapH) + 2.f && srcY1 > 1.f);
        if (snapCoversBottom && (ix1 - ix0) >= 2.f && (iy1 - iy0) >= 2.f && spanX > 1.f && spanY > 1.f) {
            if (logZoom) {
                fprintf(stderr, "[ZoomBacking] SNAP scale=%.3f vx=%.1f vy=%.1f srcY=%.1f..%.1f snapH=%d validRows=%d\n",
                        scale, params.viewport.x, params.viewport.y, srcY0, srcY1, s.snapH, s.validRows);
            }
            const float tx0 = (ix0 - srcX0) / spanX;
            const float tx1 = (ix1 - srcX0) / spanX;
            const float ty0 = (iy0 - srcY0) / spanY;
            const float ty1 = (iy1 - srcY0) / spanY;
            const float sw = std::min(ix1 - ix0, float(s.snapW) - ix0);
            const float sh = std::min(iy1 - iy0, float(s.snapH) - iy0);
            if (sw >= 1.f && sh >= 1.f) {
                st.source = {ix0, iy0, sw, sh};
                out.drawImage(s.snapImage, {params.webR.x + tx0 * params.webR.w,
                                            params.shiftY + ty0 * params.webR.y,
                                            (tx1 - tx0) * params.webR.w,
                                            (ty1 - ty0) * params.webR.y}, st);
                return;
            }
        }
    }

    // 3. Normal 1.0x scrolling & deep-zoomed fallback: draw directly from the live GPU scroll strip.
    if (logZoom) {
        fprintf(stderr, "[ZoomBacking] %s scale=%.3f vx=%.1f vy=%.1f dxPx=%d dyPx=%d validRows=%d availPx=%d snapValid=%d\n",
                availPx >= 1 ? "STRIP" : "EMPTY", scale, params.viewport.x, params.viewport.y, dxPx, dyPx, s.validRows, availPx, int(s.snapValid));
    }
    if (availPx >= 1 && s.stripImage) {
        const float visPt = float(availPx) / dpr;
        st.source = {0.f, float(s.stripH - availPx), float(w), float(availPx)};
        out.drawImage(s.stripImage, {params.webR.x, seamY - visPt, params.webR.w, visPt}, st);
    } else if (scale > 1.005f && params.viewport.y > params.webR.y &&
               params.viewport.fixedTopMask == 0 && liveFrame) {
        // Deep zoomed upward scroll beyond ring capacity: extend live top edge cleanly instead of flashing blank chromeColor.
        st.source = {0.f, 0.f, float(w), std::min(4.f, float(h))};
        out.drawImage(liveFrame, {params.webR.x, 0.f, params.webR.w, seamY}, st);
    }
}

} // namespace safarium
