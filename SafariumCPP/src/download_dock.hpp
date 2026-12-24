#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace safarium {

struct DownloadDockItem {
    uint32_t id = 0;
    std::string fullPath;
    int64_t receivedBytes = 0;
    int64_t totalBytes = 0;
    bool inProgress = false;
    bool complete = false;
    bool canceled = false;
    double bytesPerSecond = 0.0;
};

void setDownloadDockCancelHandler(std::function<void(uint32_t)> handler);
// The macOS implementation queues these values on the main thread after the CEF callback returns.
void beginDownloadDockFlight(DownloadDockItem item, float originXPt, float originYPt,
                             float toolbarXPt, float toolbarYPt, void* nativeWindowHandle);
void pollDownloadDockFlights();
void syncDownloadDockProgress(DownloadDockItem item);
void finishDownloadDockProgress(uint32_t id, std::string finalPath, bool success);
void unpublishAllDownloadDockProgress();

} // namespace safarium
