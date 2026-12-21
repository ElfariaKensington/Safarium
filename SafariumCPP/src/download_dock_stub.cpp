#include "download_dock.hpp"

namespace safarium {

void setDownloadDockCancelHandler(std::function<void(uint32_t)>) {}
void beginDownloadDockFlight(const DownloadDockItem&, float, float, float, void*) {}
void pollDownloadDockFlights() {}
void syncDownloadDockProgress(const DownloadDockItem&) {}
void finishDownloadDockProgress(uint32_t, const std::string&, bool) {}
void unpublishAllDownloadDockProgress() {}

} // namespace safarium
