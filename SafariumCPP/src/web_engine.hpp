#pragma once

#include "image.hpp"
#include "browser_settings.hpp"
#include "privacy_engine.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace safarium {

struct WebDownloadUpdate {
    uint32_t id = 0;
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
    std::function<void(bool)> setPaused;
};

struct WebContextMenuParams {
    int x = 0;
    int y = 0;
    std::string linkUrl;
    std::string sourceUrl;
    std::string selectionText;
    bool isEditable = false;
    bool canGoBack = false;
    bool canGoForward = false;
};

enum class WebJsDialogType {
    Alert = 0,
    Confirm = 1,
    Prompt = 2
};

struct WebJsDialogRequest {
    WebJsDialogType type = WebJsDialogType::Alert;
    std::string originUrl;
    std::string message;
    std::string defaultPrompt;
};

struct WebFileDialogRequest {
    std::string title;
    std::string defaultFilePath;
    bool multiple = false;
};

struct WebTabCallbacks {
    std::function<void(const std::string& title)> onTitleChange;
    std::function<void(const std::string&, const std::vector<uint8_t>&)> onFavicon;
    std::function<void(const std::string& url)> onAddressChange;
    std::function<void(bool isLoading, bool canGoBack, bool canGoForward)> onLoadingStateChange;
    std::function<void(float progress)> onLoadingProgress;
    std::function<void(int activeMatch, int totalMatches)> onFindResult;
    std::function<void(const WebDownloadUpdate& dl)> onDownloadUpdated;
    std::function<void()> onFrameReady;
    std::function<void(const std::string& url)> onLoadStart;
    std::function<void(int httpStatus)> onLoadEnd;
    std::function<void(const std::string& msg)> onConsoleMessage;
    std::function<void(const WebContextMenuParams& params)> onContextMenu;
    std::function<void(const WebJsDialogRequest& req)> onJsDialog;
    std::function<void(const WebFileDialogRequest& req)> onFileDialog;
    std::function<void(bool fullscreen)> onFullscreenChange;
    std::function<void(bool audible)> onAudioStateChange;
    std::function<void(const std::string& url)> onOpenNewTab;
    bool privateMode = false;
    bool initialDarkMode = false;
};

class WebTab {
public:
    virtual ~WebTab() = default;

    virtual void navigate(const std::string& url) = 0;
    virtual void goBack() = 0;
    virtual void goForward() = 0;
    virtual void reload(bool ignoreCache = false) = 0;
    virtual void stop() = 0;

    virtual void resize(int widthPt, int heightPt, float scaleFactor) = 0;
    virtual bool consumeFrame(lg::Image& outImage) = 0;
    virtual float framePixelStdDev() const = 0;
    virtual bool sampleHeadingBandContrast(float& meanLum, float& maxLum, float& minLum) const {
        meanLum = maxLum = minLum = 0.0f; return false;
    }

    virtual void sendMouseMove(int x, int y, bool mouseLeave, uint32_t modifiers = 0) = 0;
    virtual void sendMouseClick(int x, int y, int button, bool mouseUp, int clickCount) = 0;
    virtual void sendMouseWheel(int x, int y, int deltaX, int deltaY) = 0;
    virtual void sendKeyEvent(int keyCode, uint32_t charCode, bool isDown, uint32_t modifiers, int nativeKeyCode = 0) = 0;
    virtual void sendCharEvent(uint32_t charCode, uint32_t modifiers) = 0;

    virtual void setZoomFactor(float zoomFactor) = 0;
    virtual void setColorScheme(bool dark) = 0;
    virtual void setAudioMuted(bool muted) = 0;
    virtual bool isAudioMuted() const = 0;
    virtual void printToPdf(const std::string& path,
                            std::function<void(const std::string& path, bool ok)> onDone) = 0;
    virtual void respondToJsDialog(bool ok, const std::string& promptInput = "") = 0;
    virtual void respondToFileDialog(const std::vector<std::string>& filePaths) = 0;
    virtual void copySelection() = 0;
    virtual void pasteClipboard() = 0;
    virtual void clearDevToolsOverlay() = 0;
    virtual std::unique_ptr<WebTab> createDevToolsTab(int widthPt, int heightPt, float scaleFactor,
                                                      WebTabCallbacks callbacks,
                                                      int inspectX = 0, int inspectY = 0) = 0;

    virtual void find(const std::string& text, bool forward, bool matchCase, bool findNext) = 0;
    virtual void stopFinding() = 0;
    virtual void executeJavaScript(const std::string& code) = 0;
    virtual void startDownload(const std::string& url) = 0;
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
    void pumpMessageLoop();

    void applySettings(const BrowserSettingsData& settings);
    void setDownloadsDirectory(const std::string& dir);

    std::unique_ptr<WebTab> createTab(const std::string& initialUrl,
                                      int widthPt, int heightPt, float scaleFactor,
                                      WebTabCallbacks callbacks);

private:
    WebEngine() = default;
    bool initialized_ = false;
#ifdef __APPLE__
    bool libraryLoaded_ = false;
#endif
    PrivacyEngine* privacyEngine_ = nullptr;
    std::string downloadsDir_;
};

} // namespace safarium
