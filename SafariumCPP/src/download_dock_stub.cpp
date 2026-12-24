#include "download_dock.hpp"

namespace safarium {

void setDownloadDockCancelHandler(std::function<void(uint32_t)>) {}
void beginDownloadDockFlight(DownloadDockItem, float, float, float, float, void*) {}
void pollDownloadDockFlights() {}
void syncDownloadDockProgress(DownloadDockItem) {}
void finishDownloadDockProgress(uint32_t, std::string, bool) {}
void unpublishAllDownloadDockProgress() {}

} // namespace safarium
