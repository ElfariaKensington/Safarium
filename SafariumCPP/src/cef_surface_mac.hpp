#pragma once
#include "image.hpp"
#include <cstdint>
#include <memory>
#include <functional>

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
                                                              CefSurfaceStats& outStats,
                                                              bool computeStats = true);
    std::shared_ptr<lg::NativeImageSurface> decodeEncodedImageToSurface(const uint8_t* bytes,
                                                                        size_t length,
                                                                        bool sampleBand,
                                                                        CefSurfaceStats& outStats);
    void clear();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Returns true when macOS accelerated IOSurface paint should be enabled.
bool useMacAcceleratedPaint();

uintptr_t createMacNativeTabContainer(int widthPt, int heightPt);
void destroyMacNativeTabContainer(uintptr_t containerHandle);
void* macNativeTabContainerNSView(uintptr_t containerHandle);
void attachMacNativeTabContainerForInit(uintptr_t containerHandle, uintptr_t hostWindowNumber, int widthPt, int heightPt);
class WebTab;
void focusMacNativeTabForFullscreen(WebTab& tab);
void syncMacNativeTabChildView(uintptr_t containerHandle);
void resizeMacNativeTabContainer(uintptr_t containerHandle, int widthPt, int heightPt);
bool syncMacNativeTabContainer(uintptr_t containerHandle, uintptr_t hostWindowNumber,
                               float clipX, float clipY, float clipW, float clipH,
                               float frameX, float frameY, float frameW, float frameH,
                               bool visible,
                               float bgR = 0.086f, float bgG = 0.086f, float bgB = 0.094f,
                               float presentationScale = 1.f);
void hideMacNativeWebUnderlay(uintptr_t hostWindowNumber);
void attachMacNativeTabContainerToFullscreenView(uintptr_t containerHandle, void* nsFullscreenView);
void detachMacNativeTabContainerFromFullscreenView(uintptr_t containerHandle, void* nsFullscreenView);
bool detachMacNativeTabContainerFromWindow(uintptr_t containerHandle, void* cefWindowHandle);
void macScreenPointForBrowserPoint(uintptr_t containerHandle, int x, int y, float& outScreenX, float& outScreenY);
bool buildMacCefKeyboardEvent(int windowsVk, uint32_t charCode, uint32_t cefMods, int nativeKeyCode, bool isDown, void* outCefKeyboardInputEvent);
bool macWindowDisplaySupportsHDR(uintptr_t hostWindowNumber);
bool macSystemTextSelectionColor(bool darkMode, float& outR, float& outG, float& outB);
std::vector<uint8_t> macRenderThinMonogramRGBA(const std::string& text, int sizePx);
bool copyImagePngToMacPasteboard(const uint8_t* pngData, size_t pngSize);

#ifdef SAFARIUM_HEADLESS_TESTS
int runMacWindowTest(const std::function<int()>& test);
#endif
struct MacTestWindowMetrics {
    bool visible = false;
    bool zoomed = false;
    float x = 0, y = 0, w = 0, h = 0;
};
uintptr_t createMacOffscreenTestWindow(int widthPt, int heightPt);
void destroyMacOffscreenTestWindow(uintptr_t windowNumber);
MacTestWindowMetrics queryMacTestWindowMetrics(uintptr_t windowNumber);
bool macProbeMenuAndWindowKeyEquivalent(uintptr_t windowNumber, unsigned short macKeyCode, char asciiChar, bool shift, bool cmd);
bool macVerifyReopenMenuItemShortcut(std::string& outTitle, std::string& outKeyEq, bool& outHasShiftCmd, bool& outEnabled);

#endif

} // namespace safarium
