#pragma once
#include "image.hpp"
#include <chrono>
#include <cstdint>
#include <memory>
#include <functional>

namespace safarium {

#if defined(__APPLE__)
// The viewport that requested the JPEG can be several scroll events behind
// the one being displayed when decoding completes. Zero scale means unknown.
struct CefCaptureViewport {
    float x = 0, y = 0, scale = 0;
    float fixedHeaderHeight = 0;
    float cropTopFraction = 0.0f;
    std::chrono::steady_clock::time_point requestedAt{};
};
CefCaptureViewport macCaptureViewport(const lg::NativeImageSurface& surface);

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
    std::shared_ptr<lg::NativeImageSurface> decodeEncodedImageToSurface(
        const uint8_t* bytes, size_t length, bool sampleBand, CefSurfaceStats& outStats,
        std::shared_ptr<const std::vector<uint8_t>> navigationData = {}, CefCaptureViewport viewport = {});
    void clear();
    void trimIdle();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Returns true when macOS accelerated IOSurface paint should be enabled.
bool useMacAcceleratedPaint();
std::shared_ptr<const std::vector<uint8_t>> macNavigationData(const lg::NativeImageSurface& surface);

// Downscales a MacIOSurfaceFrame directly from its locked BGRA IOSurface without
// materializing a full-resolution RGBA CPU copy inside lg::Image.
bool downscaleMacNativeSurfaceRGBA(const lg::NativeImageSurface& surface,
                                   int maxWidth,
                                   std::vector<uint8_t>& outRgba,
                                   int& outWidth,
                                   int& outHeight);

// Decodes an encoded background thumbnail JPEG/PNG directly into a CPU BGRA buffer
// without allocating an IOSurface or MTLTexture.
bool decodeMacEncodedImageToBGRA(const uint8_t* bytes,
                                 size_t length,
                                 std::vector<uint8_t>& outBgra,
                                 CefSurfaceStats& outStats,
                                 float cropTopFraction = 0.0f);

uintptr_t createMacNativeTabContainer(int widthPt, int heightPt);
void destroyMacNativeTabContainer(uintptr_t containerHandle);
void* macNativeTabContainerNSView(uintptr_t containerHandle);
bool macHasWebSelection(uintptr_t containerHandle);
void attachMacNativeTabContainerForInit(uintptr_t containerHandle, uintptr_t hostWindowNumber, int widthPt, int heightPt);
class WebTab;
void setMacNativeTabWebFocus(uintptr_t handle, bool focused);
void syncMacNativeTabWebFocus(uintptr_t handle);
void focusMacNativeTabForFullscreen(WebTab& tab);
void syncMacNativeTabChildView(uintptr_t containerHandle);
void setMacNavigationCover(uintptr_t containerHandle, const std::shared_ptr<lg::NativeImageSurface>& surface);
void notifyMacNativeTabHidden(uintptr_t containerHandle);
void setMacNativeWindowOccluded(uintptr_t hostWindowNumber, bool occluded);
void resizeMacNativeTabContainer(uintptr_t containerHandle, int widthPt, int heightPt);
bool macSupportsNativeTopContentInset();
void setMacNativeTabTopInset(uintptr_t containerHandle, int topInsetPt);
void setMacNativeTabFullscreenInsetSuppressed(uintptr_t containerHandle, bool suppressed);
struct MacToolbarBackdropParams {
    uint64_t slotId = 0;
    float x = 0.f, y = 0.f, w = 0.f, topBarH = 52.f;
    float r = 1.f, g = 1.f, b = 1.f;
    float fixedR = 1.f, fixedG = 1.f, fixedB = 1.f, fixedA = 1.f;
    bool hasFixedHeader = false;
    bool darkMode = false;
    bool refractive = false;
    float frost = 0.f;
    bool disableHDR = false;
    bool overlayOpaque = false;
    bool reducedMotion = false;
    bool atRest = false;
};
void syncMacNativeToolbarBackdrop(uintptr_t hostWindowNumber, const MacToolbarBackdropParams& params);
bool syncMacNativePreviewGlass(uintptr_t hostWindowNumber, lg::Rect box, bool dark);
void hideMacNativeToolbarBackdrop(uintptr_t hostWindowNumber);
struct MacNativeCaretState {
    bool visible = false;
    float x = 0.f, y = 0.f, w = 0.f, h = 0.f;
    float clipX = 0.f, clipY = 0.f, clipW = 0.f, clipH = 0.f;
    float r = 0.f, g = 0.f, b = 0.f, a = 0.f;
    float editStamp = -1.f;
};
void syncMacNativeCaret(uintptr_t hostWindowNumber, const MacNativeCaretState& state);
void syncMacNativeViewsForResize(uintptr_t hostWindowNumber,
                                 float clipX, float clipY, float clipW, float clipH,
                                 float toolbarX, float toolbarW, float toolbarTopBarH);
bool syncMacNativeTabContainer(uintptr_t containerHandle, uintptr_t hostWindowNumber,
                               float clipX, float clipY, float clipW, float clipH,
                               float frameX, float frameY, float frameW, float frameH,
                               bool visible,
                               float bgR = 0.086f, float bgG = 0.086f, float bgB = 0.094f,
                               float presentationScale = 1.f);
void hideMacNativeWebUnderlay(uintptr_t hostWindowNumber);
void syncMacNativeChromeDropZone(uintptr_t hostWindowNumber,
                                 float x, float y, float w, float h, bool visible);
float macWindowBackingScaleFactor(uintptr_t hostWindowNumber);
void attachMacNativeTabContainerToFullscreenView(uintptr_t containerHandle, void* nsFullscreenView);
void detachMacNativeTabContainerFromFullscreenView(uintptr_t containerHandle, void* nsFullscreenView);
void reattachMacNativeTabContainerToWindow(uintptr_t containerHandle, uintptr_t hostWindowNumber,
                                           float clipX, float clipY, float clipW, float clipH,
                                           float frameX, float frameY, float frameW, float frameH,
                                           bool visible);
bool detachMacNativeTabContainerFromWindow(uintptr_t containerHandle, void* cefWindowHandle);
void macScreenPointForBrowserPoint(uintptr_t containerHandle, int x, int y, float& outScreenX, float& outScreenY);
void macFinishWebContextPress(uintptr_t hostWindowNumber);
bool buildMacCefKeyboardEvent(int windowsVk, uint32_t charCode, uint32_t cefMods, int nativeKeyCode, bool isDown, void* outCefKeyboardInputEvent);
bool macWindowDisplaySupportsHDR(uintptr_t hostWindowNumber);
bool macSystemTextSelectionColor(bool darkMode, float& outR, float& outG, float& outB);
bool macSystemAccentColor(bool darkMode, float& outR, float& outG, float& outB);
std::vector<uint8_t> macRenderThinMonogramRGBA(const std::string& text, int sizePx);
std::vector<uint8_t> macRenderProfilePatternBackdropRGBA(const std::string& symbol,
                                                         int widthPt, int heightPt, float scale,
                                                         float bgR, float bgG, float bgB, bool darkMode,
                                                         int& outW, int& outH);
bool copyImagePngToMacPasteboard(const uint8_t* pngData, size_t pngSize);
void macRegisterOptionFlagsCallback(void* token, std::function<void(bool)> callback);
void macUnregisterOptionFlagsCallback(void* token);
struct MacLookUpHit {
    std::string term;
    std::string linkUrl;
    std::string documentUrl;
    float rectX = 0, rectY = 0, rectW = 0, rectH = 0;
    float textLuma = -1.f, bgLuma = -1.f;
};
void macShowLookUp(uintptr_t hostWindowNumber, const std::string& text,
                   float rectX, float rectY, float rectW, float rectH,
                   float fallbackX, float fallbackY,
                   float textLuma = -1.f, float bgLuma = -1.f);
void macShowLookUpLink(uintptr_t hostWindowNumber, const std::string& linkUrl,
                       const std::string& documentUrl,
                       float rectX, float rectY, float rectW, float rectH,
                       float pointerX, float pointerY,
                       float textLuma = -1.f, float bgLuma = -1.f);
void macDismissLookUp();
void macClearLookUpMouseSuppression(uintptr_t hostWindowNumber);
void macRegisterQuickLookCallback(
    void* token, std::function<uintptr_t()> windowNumberProvider,
    std::function<void(float winX, float winY)> quickLookCallback,
    std::function<void(float winX, float winY, std::function<void(MacLookUpHit)>)> forcePrepareCallback,
    std::function<void(bool suppress)> suppressPageClickCallback = {});
void macUnregisterQuickLookCallback(void* token);
void macRegisterFullScreenTitlebar(void* token, std::function<uintptr_t()> windowNumberProvider,
                                   std::function<void()> wakeCallback);
void macUnregisterFullScreenTitlebar(void* token);
void macRegisterWindowResizeCallback(void* token, std::function<uintptr_t()> windowNumberProvider,
                                     std::function<void()> onResize);
void macUnregisterWindowResizeCallback(void* token);
void macSetWindowButtonsTransparent(uintptr_t hostWindowNumber, bool transparent);
bool macWindowIsFullScreen(uintptr_t hostWindowNumber);
float macSyncFullScreenTitlebar(uintptr_t hostWindowNumber, bool allowToolbar);
std::string macEnsureNotificationForegroundDelegate();
bool macIsSpeechSpeaking();
void macStartSpeakingText(const std::string& text);
void macStopSpeakingText();
void macShowSpellingPanel(const std::string& text);
void macShowSubstitutionsPanel();
void macShowFontsPanel();
void macShowColorsPanel();
bool macTextMenuPref(int kind);
bool macToggleTextMenuPref(int kind);
bool macStartFileDragSession(uintptr_t hostWindowNumber, const std::vector<std::string>& filePaths);
lg::Image macTextDragPreview(uintptr_t hostWindowNumber, const std::string& text);

#ifdef SAFARIUM_HEADLESS_TESTS
struct MacTestToolbar {
    float r = 0, g = 0, b = 0, alpha = 0;
    bool blurred = false;
    float blurRadius = 0;
    bool animating = false;
};
MacTestToolbar macToolbarForTesting(uintptr_t windowNumber);
bool macUnderlayMatchesPageForTesting(uintptr_t windowNumber);
uintptr_t visibleMacPreviewForTesting(uintptr_t windowNumber, lg::Rect& box, bool* dark = nullptr);
int runMacWindowTest(const std::function<int()>& test);
#endif
struct MacTestWindowMetrics {
    bool visible = false;
    bool zoomed = false;
    float x = 0, y = 0, w = 0, h = 0;
    float alpha = 1.f;
};
uintptr_t createMacOffscreenTestWindow(int widthPt, int heightPt, bool simulateKey = false);
void destroyMacOffscreenTestWindow(uintptr_t windowNumber);
void setMacOffscreenTestWindowTitle(uintptr_t windowNumber, const std::string& title);
std::string macOffscreenTestWindowTitle(uintptr_t windowNumber);
MacTestWindowMetrics queryMacTestWindowMetrics(uintptr_t windowNumber);
bool macProbeMenuAndWindowKeyEquivalent(uintptr_t windowNumber, unsigned short macKeyCode, char asciiChar, bool shift, bool cmd);
bool macVerifyReopenMenuItemShortcut(std::string& outTitle, std::string& outKeyEq, bool& outHasShiftCmd, bool& outEnabled);
bool macVerifyNowPlayingArtworkReplacement();

#endif

} // namespace safarium
