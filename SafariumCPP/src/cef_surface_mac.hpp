#pragma once
#include "image.hpp"
#include <cstdint>
#include <memory>

namespace safarium {

#if defined(__APPLE__)
struct CefSurfaceStats {
    int width = 0;
    int height = 0;
    float stdDev = 0.0f;
    float bandMean = 0.0f;
    float bandMax = 0.0f;
    float bandMin = 0.0f;
    bool hasBand = false;
};

class CefMacSurfacePool {
public:
    CefMacSurfacePool();
    ~CefMacSurfacePool();
    CefMacSurfacePool(const CefMacSurfacePool&) = delete;
    CefMacSurfacePool& operator=(const CefMacSurfacePool&) = delete;

    // Copies a CEF OnAcceleratedPaint IOSurfaceRef into a pool-owned IOSurface via Metal blit.
    // Returns nullptr if the surface format is unsupported or Metal is unavailable.
    std::shared_ptr<lg::NativeImageSurface> copyFromIOSurface(void* srcIOSurface,
                                                              bool sampleBand,
                                                              CefSurfaceStats& outStats);
    void clear();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Returns true when macOS accelerated IOSurface paint should be enabled.
bool useMacAcceleratedPaint();

// Returns the maximum refresh rate (Hz) across connected displays (minimum 60, fallback 120).
int macMaxDisplayRefreshRate();
#endif

} // namespace safarium
