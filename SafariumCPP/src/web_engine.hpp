#pragma once

#include "image.hpp"
#include "platform.hpp"
#include "renderer.hpp"
#include "elements.hpp"
#include "browser_settings.hpp"
#include "privacy_engine.hpp"
#include "touch_artwork.hpp"
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace safarium {

struct Json;
enum class WebPinchPhase { Begin, Update, End };
enum class WebPinchRoute { WheelFirst, PageHandled, Direct };
enum class DevToolsDock { Bottom, Left, Right, Separate };

struct WebDownloadOptions {
    bool saveAs = false;
    uint32_t retryOf = 0;
};

struct WebDownloadUpdate {
    uint32_t id = 0;
    uint32_t retryOf = 0;
    std::string filename;
    std::string fullPath;
    std::string url;
    int64_t receivedBytes = 0;
    int64_t totalBytes = 0;
    int percentComplete = 0;
    bool inProgress = false;
    bool complete = false;
    bool canceled = false;
    bool paused = false;
    std::string interruption;
    std::function<void(bool)> setPaused;
    std::function<void()> cancel;
};

enum class WebMediaType {
    None = 0,
    Image,
    Video,
    Audio,
    Canvas,
    File,
    Plugin
};

struct WebCustomMenuItem {
    int commandId = 0;
    std::string label;
    bool enabled = true;
    bool checked = false;
    bool separator = false;
    bool isNative = false;
    bool isRadio = false;
    int groupId = 0;
    std::vector<WebCustomMenuItem> children;
};

struct WebContextMenuParams {
    int x = 0;
    int y = 0;
    std::string pageUrl;
    std::string frameUrl;
    std::string linkUrl;
    std::string sourceUrl;
    std::string selectionText;
    WebMediaType mediaType = WebMediaType::None;
    uint32_t mediaStateFlags = 0;
    uint32_t editStateFlags = 0xFFFFFFFFu;
    bool isEditable = false;
    bool isSubframe = false;
    bool canGoBack = false;
    bool canGoForward = false;
    std::vector<WebCustomMenuItem> customItems;
};

enum class WebJsDialogType {
    Alert = 0,
    Confirm = 1,
    Prompt = 2,
    BeforeUnload = 3
};

struct WebJsDialogRequest {
    WebJsDialogType type = WebJsDialogType::Alert;
    std::string originUrl;
    std::string message;
    std::string defaultPrompt;
    bool isReload = false;
    std::string pageTitle;
};

struct WebFileDialogRequest {
    std::string title;
    std::string defaultFilePath;
    bool multiple = false;
    enum class Mode { OpenFiles, OpenFolders, SaveFile };
    Mode mode = Mode::OpenFiles;
    std::vector<std::pair<std::string, std::vector<std::string>>> filters;
};

struct PagePrivacy {
    struct Tracker { std::string entity, owner, category; int count = 0; };
    std::vector<Tracker> trackers;
    int blocked = 0;
    int stripped = 0;
    int cookies = 0;
    int fingerprints = 0;
    int bounces = 0;
    bool upgraded = false;
};

struct WebPageLoadError {
    std::string failedUrl;
    int errorCode = 0;
    std::string errorText;
};

enum class WebRenderTermination { Crashed, Killed, OutOfMemory, LaunchFailed, EvictedForMemory, Abnormal };

enum class OpenDisposition { Default, Background, Foreground, Window, PrivateWindow };

struct PageViewport {
    float x = 0, y = 0, contentHeight = 0, height = 0, scale = 1;
    bool innerUp = false, innerDown = false, left = false, right = false;
    bool consumesPinch = false, pinching = false, hasInnerMetrics = false;
    bool viewportOverlay = false;
    bool pinchOnImage = false;
    uint64_t fixedTopMask = 0;
    float fixedHeaderHeight = 0;
};

struct NativeVideoEvent {
    std::string id;
    std::string srcUrl;
    float x = 0, y = 0, w = 0, h = 0;
    bool visible = false;
    bool autoplay = false;
};

struct ExtensionPopupContext {
    std::string id, url, title;
    int tabID = 1, width = 0, height = 0;
    bool loading = false;
    std::function<void()> reload, close;
    std::function<void(int, int)> resize;
};

struct WebTabCallbacks {
    std::shared_ptr<ExtensionPopupContext> extensionPopup;
    std::function<uintptr_t()> displayWindow;
    std::function<void(const PageViewport&)> onViewport;
    std::function<void(float,float)> onScrollOffset;
    std::function<void(float,float,float)> onPageBackground;
    std::function<void(bool hasFixed, float r, float g, float b, float a, bool overlay,
                       bool fullWidthOpaqueTop, bool extendColor)> onFixedHeaderColor;
    std::function<void(bool hasEdge, float r, float g, float b)> onEdgeContentColor;
    std::function<void()> onNavigationReady;
    std::function<void(std::chrono::steady_clock::time_point captureAfter)> onBeforeMainNavigation;
    std::function<bool(const std::string&)> onAppLink;
    std::function<void(int,bool,float,float,bool)> onSpaceScroll;
    std::function<void(const std::string& title)> onTitleChange;
    std::function<void(const std::string& url)> onLinkHover;
    std::function<void(const std::string&, const std::vector<uint8_t>&)> onFavicon;
    std::function<void(const std::string& url)> onAddressChange;
    std::function<void(bool isLoading, bool canGoBack, bool canGoForward)> onLoadingStateChange;
    std::function<void(float progress)> onLoadingProgress;
    std::function<void(int activeMatch, int totalMatches)> onFindResult;
    std::function<void(const WebDownloadUpdate& dl)> onDownloadUpdated;
    std::function<void(const std::string& host, std::function<void(bool allow)> respond)> onDownloadPermissionRequest;
    std::function<void()> onFrameReady;
    std::function<void(const std::string& url)> onLoadStart;
    std::function<void(int httpStatus)> onLoadEnd;
    std::function<void(const WebPageLoadError&)> onLoadError;
    std::function<void(WebRenderTermination)> onRenderProcessTerminated;
    std::function<void(bool)> onRenderProcessResponsivenessChanged;
    std::function<void(const std::string& msg)> onConsoleMessage;
    std::function<void(const std::string&)> onDevToolsAction;
    std::function<void()> onDevToolsClosed;
    std::function<void(const WebContextMenuParams& params)> onContextMenu;
    std::function<bool(const WebContextMenuParams& params,
                       const std::vector<WebCustomMenuItem>& chromiumItems,
                       std::vector<WebCustomMenuItem>& outItems)> onBuildNativeContextMenu;
    std::function<void(int actionId)> onNativeContextMenuAction;
    std::function<void(const WebJsDialogRequest& req)> onJsDialog;
    std::function<void()> onJsDialogReset;
    std::function<void(uint64_t id, std::string headline, std::string detail, std::function<void(bool)> respond)> onPermission;
    std::function<void(uint64_t id)> onPermissionDismiss;
    std::function<void(const WebFileDialogRequest& req)> onFileDialog;
    std::function<void(bool fullscreen)> onFullscreenChange;
    std::function<bool()> onFullscreenEscape;
    std::function<void(const NativeVideoEvent& ev)> onNativeVideoEvent;
    std::function<void(const std::string& type, const std::string& json, const std::string& frameId)> onPipEvent;
    std::function<void(const uint8_t* pixels, int width, int height, bool bgra, uint64_t seq)> onPipFrame;
    std::function<void(bool hasVideo)> onHasVideoChange;
    std::function<void(bool audible)> onAudioStateChange;
    std::function<void(const std::string& url, OpenDisposition)> onOpenNewTab;
    std::function<void(const std::string& url)> onEscapeExtensionHost;
    std::function<void(uint32_t dragOp)> onDragCursorChange;
    std::function<void(lg::CursorShape cursor)> onCursorChange;
    std::function<bool(const lg::DragData& data, uint32_t allowedOps,
                       const lg::Image& dragImage, lg::Vec2 hotspot, int x, int y)> onStartDragging;
    bool privateMode = false;
    std::string privateExtensionHostId; // regular-context extension host locked to chrome-extension://<id>/ for private windows
    std::string profileId; // empty or "personal" uses the default profile context
    bool backgroundCheck = false;
    bool initialDarkMode = false;
    bool startActive = true;
    bool preferNativeChild = false;
    int initialTopInset = 0;
    bool initialRefractiveGlass = false;
    bool initialNavigationBrowserInitiated = false;
    std::string initialLinkReferrer;
};

class WebTab {
public:
    virtual ~WebTab() = default;

    // Rebind notifications on the UI thread when a live tab changes windows.
    virtual int browserIdentifier() const { return 0; }
    virtual void setCallbacks(WebTabCallbacks callbacks) = 0;
    virtual void navigate(const std::string& url, bool browserInitiated = true) = 0;
    virtual void goBack() = 0;
    virtual void goForward() = 0;
    virtual bool reload(bool ignoreCache = false) = 0;
    virtual bool hasPostData(int offset = 0) const { (void)offset; return false; }
    virtual void reloadAfterRenderProcessTermination(const std::string& fallbackUrl) { reload(); }
    virtual bool terminateUnresponsiveRenderer() { return false; }
    virtual void stop() = 0;

    virtual void resize(int widthPt, int heightPt, float scaleFactor) = 0;
    virtual bool consumeFrame(lg::Image& outImage) = 0;
    virtual int lastPaintDirtyMinY() const { return 0; }
    using FrameObserver = std::function<void(const uint8_t* bgra, int widthPx, int heightPx,
                                             std::shared_ptr<lg::NativeImageSurface> surface)>;
    using LiveFrameCallback = std::function<void(std::shared_ptr<lg::NativeImageSurface> surface, int widthPx, int heightPx)>;
    virtual void setFrameObserver(FrameObserver) {}
    virtual void setFullscreenCursorObserver(std::function<void(int cefCursorType)> observer) {
        (void)observer;
    }
    virtual void captureLiveFrameFast(LiveFrameCallback done) {
        if (done) done(nullptr, 0, 0);
    }
    virtual bool copyCurrentFrameBGRA(std::vector<uint8_t>& outBgra, int& outWidthPx, int& outHeightPx) const {
        outBgra.clear(); outWidthPx = outHeightPx = 0; return false;
    }
    virtual void getDisplayedFrameSize(int& outWidthPx, int& outHeightPx) const {
        outWidthPx = outHeightPx = 0;
    }
    virtual void exitHTMLFullscreen() {
        executeJavaScriptInAllFrames(
            "if(document.fullscreenElement||document.webkitFullscreenElement){"
            "var fn=document.exitFullscreen||document.webkitExitFullscreen||document.webkitCancelFullScreen;"
            "if(typeof fn==='function'){var p=fn.call(document);if(p&&p.catch)p.catch(function(){});}}");
    }
    virtual void prepareExitNativeFullscreen(bool applyImmediately = true) { (void)applyImmediately; }
    virtual bool hasPlayableVideo() const { return false; }
    virtual void setPictureInPictureActive(bool active) { (void)active; }
    virtual void enterPictureInPicture(std::optional<lg::Vec2> point = {}) { (void)point; }
    virtual void exitPictureInPicture(bool pauseVideo = false) { (void)pauseVideo; }
    virtual void togglePictureInPicturePlay() {}
    virtual void seekPictureInPictureRelative(double deltaSeconds) { (void)deltaSeconds; }
    virtual void seekPictureInPictureAbsolute(double targetSeconds) { (void)targetSeconds; }
    virtual void setPictureInPictureTargetSize(int widthPx, int heightPx) { (void)widthPx; (void)heightPx; }
    virtual bool drawNativePage(const lg::ElementContext&,lg::DrawList&,lg::Renderer&,lg::Rect) { return false; }
    virtual bool hasNativeChildView() const { return false; }
    virtual uintptr_t nativeChildViewHandle() const { return 0; }
    virtual void setNativeTopContentInset(int topInsetPx, bool refractiveGlass) {
        (void)topInsetPx; (void)refractiveGlass;
    }
    virtual int nativeTopContentInset() const { return 0; }
    virtual bool syncNativeChildView(uintptr_t hostWindowHandle, lg::Rect clipRect, lg::Rect frameRect,
                                     bool visible, lg::Vec4 pageBg = {}, float presentationScale = 1.f) {
        (void)hostWindowHandle; (void)clipRect; (void)frameRect; (void)visible; (void)pageBg; (void)presentationScale;
        return false;
    }
    virtual float framePixelStdDev() const = 0;
    virtual bool sampleHeadingBandContrast(float& meanLum, float& maxLum, float& minLum) const {
        meanLum = maxLum = minLum = 0.0f; return false;
    }

    virtual void sendMouseMove(int x, int y, bool mouseLeave, uint32_t modifiers = 0) = 0;
    virtual void sendMouseClick(int x, int y, int button, bool mouseUp, int clickCount, uint32_t modifiers = 0) = 0;
    virtual void sendMouseWheel(int x, int y, int deltaX, int deltaY) = 0;
    virtual void sendTrackpadScroll(int x, int y, float dx, float dy, lg::ScrollPhase) {
        if (dx || dy) sendMouseWheel(x, y, int(std::round(dx)), int(std::round(dy)));
    }
    virtual void probeScrollState(int x, int y) {}
    virtual void scrollToY(float y) {
        executeJavaScript("window.scrollTo({top:" + std::to_string(y) + ",behavior:'instant'})");
    }
    virtual void sendKeyEvent(int keyCode, uint32_t charCode, bool isDown, uint32_t modifiers, int nativeKeyCode = 0) = 0;
    virtual void sendKeyEventWithCommand(int keyCode, uint32_t charCode, uint32_t modifiers,
                                         const char* editCommand, int nativeKeyCode = 0) {
        (void)editCommand;
        sendKeyEvent(keyCode, charCode, true, modifiers, nativeKeyCode);
        sendKeyEvent(keyCode, charCode, false, modifiers, nativeKeyCode);
    }
    virtual void sendCharEvent(uint32_t charCode, uint32_t modifiers) = 0;
    virtual bool isEditableFocused() const { return false; }

    // Off-screen browser drag-and-drop forwarding (inbound DragTarget* + outbound DragSource* completion).
    virtual void dragTargetEnter(const lg::DragData&, int, int, uint32_t, uint32_t) {}
    virtual void dragTargetOver(int, int, uint32_t, uint32_t) {}
    virtual void dragTargetLeave() {}
    virtual void dragTargetDrop(int, int, uint32_t) {}
    virtual uint32_t currentDragOperation() const { return lg::DragOperation::None; }
    virtual void dragSourceEnded(int, int, uint32_t) {}
    virtual void dragSourceSystemEnded() {}

    virtual void setZoomFactor(float zoomFactor) = 0;
    virtual void setPageScale(float scale) = 0;
    virtual void sendPinch(WebPinchPhase phase, float x, float y, float factor = 1.f,
                           WebPinchRoute route = WebPinchRoute::WheelFirst) = 0;
    // Reader and Live Text each wait on one event-driven promise. Only
    // window-independent callbacks may survive a tab transfer.
    enum class RequestScope { Window, Tab, ReaderAction, LiveText };
    virtual void requestPageInfo(const std::string& method, const Json& args, std::function<void(Json)> done,
                                 RequestScope scope = RequestScope::Window) = 0;
    virtual void expirePageRequests() = 0;
    virtual void setColorScheme(bool dark) = 0;
    virtual void setAudioMuted(bool muted) = 0;
    virtual bool isAudioMuted() const = 0;
    virtual void setTabActive(bool active) { (void)active; }
    virtual void setHostWindowOccluded(bool occluded) { (void)occluded; }
    virtual bool hasEverBeenActivated() const { return true; }
    virtual bool isBrowserReady() const { return true; }
    virtual void requestBackgroundSnapshot() {}
    virtual void releaseCachedFrame() {}
    virtual void setLiveBackdropStreaming(bool active) { (void)active; }
    virtual PagePrivacy pagePrivacy() const = 0;
    virtual void printPage() = 0;
    virtual void viewPageSource() = 0;
    virtual void getPageSource(std::function<void(std::string)> completion) = 0;
    virtual void printToPdf(const std::string& path,
                            std::function<void(const std::string& path, bool ok)> onDone) = 0;
    virtual void respondToJsDialog(bool ok, const std::string& promptInput = "") = 0;
    virtual void respondToFileDialog(const std::vector<std::string>& filePaths) = 0;
    virtual void copySelection() = 0;
    virtual void pasteClipboard() = 0;
    virtual void pasteAndMatchStyle() { pasteClipboard(); }
    virtual void copyImageAt(int, int, const std::string& = {}) {}
    virtual void executeContextMenuCommand(int) {}
    virtual void cancelContextMenu() {}
    virtual void cutSelection() {}
    virtual void selectAll() {}
    virtual void undo() {}
    virtual void redo() {}
    virtual void clearDevToolsOverlay() = 0;
    virtual bool showDevTools(int, int, DevToolsDock) { return false; }
    virtual bool devToolsReady() const { return false; }
    virtual bool devToolsFocused() const { return false; }
    virtual void layoutDevTools(DevToolsDock, uintptr_t, lg::Rect, bool) {}

    virtual void find(const std::string& text, bool forward, bool matchCase, bool findNext) = 0;
    virtual void stopFinding() = 0;
    virtual void executeJavaScript(const std::string& code) = 0;
    virtual void executeJavaScriptInAllFrames(const std::string& code) = 0;
    // Explicit browser commands only. Renderer requests use the permission callbacks.
    virtual void startDownload(const std::string& url, WebDownloadOptions options = {}) = 0;
    virtual void setFocus(bool focused) = 0;
    virtual void close() = 0;
};

class WebEngine {
public:
    static WebEngine& shared();
    static int executeSubprocess(int argc, char** argv, void* sandbox);

    bool initialize(int argc, char** argv, void* sandbox,
                    PrivacyEngine* privacyEngine,
                    const std::string& downloadsDir);
    void shutdown();

    bool isAvailable() const { return initialized_; }
    bool canCreateTabs() const { return initialized_ || mockFallback_; }
    void enableMockFallback() { mockFallback_ = true; }
    void pumpMessageLoop();
    lg::Image decodeFavicon(const std::vector<uint8_t>& png, bool& needsLightBacking, TouchArtwork* artwork = nullptr) const;

    void applySettings(const BrowserSettingsData& settings);
    void allowInsecureHTTPForHost(const std::string& host, bool isPrivate);
    void resetPrivateSession();
    void clearProfileData(const std::string& profileId);
    void setDownloadsDirectory(const std::string& dir);
    using ExtensionCompletion = std::function<void(bool, std::string)>;
    void loadUnpackedExtension(const std::string& directory, ExtensionCompletion done);
    void setExtensionEnabled(const std::string& id, bool enabled, ExtensionCompletion done);
    void setExtensionPrivateAccess(const std::string& id, bool enabled, ExtensionCompletion done);
    // Empty access and bindings read the current values without changing them.
    void extensionDetails(const std::string& id, const std::string& access,
                          const std::vector<std::pair<std::string, std::string>>& bindings, ExtensionCompletion done,
                          const std::string& host = {});
    void uninstallExtension(const std::string& id, ExtensionCompletion done);
    void removeDescribedExtension(const std::string& id, ExtensionCompletion done);

    std::unique_ptr<WebTab> createTab(const std::string& initialUrl,
                                      int widthPt, int heightPt, float scaleFactor,
                                      WebTabCallbacks callbacks);

private:
    WebEngine() = default;
    bool initialized_ = false;
    bool mockFallback_ = false;
#ifdef __APPLE__
    bool libraryLoaded_ = false;
#endif
    PrivacyEngine* privacyEngine_ = nullptr;
    std::string downloadsDir_;
};

} // namespace safarium
