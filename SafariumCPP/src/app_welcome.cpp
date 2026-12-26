#include "safarium_app.hpp"
#include "welcome.hpp"
#include <algorithm>
#include <cstdio>
#include <utility>
#ifdef __linux__
#include "include/cef_image.h"
#endif

namespace safarium {
using namespace lg;
namespace {
Image decodeBundledJPEG(std::span<const uint8_t> bytes) {
#ifdef __linux__
    // The GL image loader supports PNG. Use Chromium for the bundled JPEGs.
    if (!WebEngine::shared().isAvailable()) return {};
    auto image = CefImage::CreateImage();
    if (!image || !image->AddJPEG(1, bytes.data(), bytes.size())) return {};
    int w = 0, h = 0;
    auto bitmap = image->GetAsBitmap(1, CEF_COLOR_TYPE_RGBA_8888, CEF_ALPHA_TYPE_PREMULTIPLIED, w, h);
    if (!bitmap || !bitmap->GetRawData()) return {};
    return Image::fromPixels(w, h, {static_cast<const uint8_t*>(bitmap->GetRawData()), bitmap->GetSize()},
                             PixelFormat::PremultipliedRGBA8);
#else
    return loadImage(bytes);
#endif
}
} // namespace

Image SafariumApp::loadWallpaper(const std::filesystem::path& path) const {
    if (path.extension() == ".jpg") return loadBundledJPEG(path, decodeBundledJPEG);
    return loadImageFile(path);
}

void SafariumApp::beginWelcome(bool firstLaunch) {
    auto& prefs = settingsStore_.data();
    if (welcome_ || privateMode_ || auxiliaryWindow_ != AuxiliaryWindow::None ||
        (!firstLaunch && !prefs.welcomePending)) return;
    if (firstLaunch) {
        // Interrupted launches resume at setup without replaying the film.
        prefs.welcomePending = true;
        if (!settingsStore_.save()) std::fprintf(stderr, "Could not save first-launch state.\n");
    }
    WelcomeScreen::Wallpapers papers{};
    constexpr const char* ids[] = {"safari-27-blue", "safari-27-pink", "safari-27-orange"};
    for (int i = 0; i < 3; ++i) {
        auto it = std::find_if(wallpapers_.begin(), wallpapers_.end(),
            [&](const auto& entry) { return entry.id == ids[i]; });
        if (it != wallpapers_.end())
            papers[i+1] = {int(it-wallpapers_.begin()), loadWallpaper(it->thumb)};
    }
    welcome_ = std::make_unique<WelcomeScreen>(firstLaunch, BrowserSettingsStore::componentsDir().parent_path(),
                                               std::move(papers), decodeBundledJPEG);
    welcome_->discoverBrowsers = [] {
        std::vector<std::string> names;
        for (const auto& profile : discoverImportProfiles())
            if (std::find(names.begin(), names.end(), profile.browser) == names.end())
                names.push_back(profile.browser);
        return names;
    };
}

void SafariumApp::releaseWelcome() {
    welcome_.reset();
    welcomeTrafficPress_ = -1;
    pointerDown_ = false;
    if (activeTabIsStartPage() && !isFileDialogOpen()) bar_.focusAddress();
    if (profile_->nativeLifecycle) refreshApplicationMenuBar();
    wakeDisplay();
}

void SafariumApp::finishWelcome(bool apply, bool immediately) {
    if (!welcome_) return;
    if (!welcome_->closing()) {
        auto next = settingsStore_;
        next.data().welcomePending = false;
        if (apply) welcome_->apply(next.data());
        if (next.save()) {
            settingsStore_.data() = std::move(next.data());
            const auto& prefs = settingsStore_.data();
            selectedWallpaperIdx_ = prefs.startPageWallpaperIndex;
            showBackgroundImg_ = prefs.showBackgroundImage;
            syncTabLayout();
        } else if (apply) {
            welcome_->saveFailed();
            wakeDisplay();
            return;
        }
        welcome_->close(prefersReducedMotion());
    }
    if (immediately || prefersReducedMotion()) releaseWelcome();
    else wakeDisplay();
}

void SafariumApp::welcomeInput(const InputEvent& ev) {
    using E = InputEvent;
    if (ev.type == E::FocusLost || ev.type == E::Cancel || ev.type == E::FocusGained) {
        bar_.input(ev);
        pointerDown_ = false;
        welcomeTrafficPress_ = -1;
    }
    if (ev.type == E::PointerLeave) mouse_ = {-100,-100};
    if (ev.type == E::MouseMove || ev.type == E::MouseDown || ev.type == E::MouseUp) mouse_ = {ev.x,ev.y};
    if (ev.type == E::MouseDown || ev.type == E::MouseUp) {
        pointerDown_ = ev.type == E::MouseDown;
        const int light = bar_.lights.visible ? hitTestTrafficLights(mouse_,bar_.lights) : -1;
        if (pointerDown_ && light >= 0) { welcomeTrafficPress_ = light; return; }
        if (!pointerDown_ && welcomeTrafficPress_ >= 0) {
            if (std::exchange(welcomeTrafficPress_,-1) == light && bar_.windowAction) bar_.windowAction(light);
            return;
        }
    }
    if (ev.type == E::KeyDown && (ev.cmd || ev.ctrl) && !ev.alt) {
        const char key = ev.ch >= 1 && ev.ch <= 26 ? char('a'+ev.ch-1) : ev.ch;
        if (key == 'w') closeWindow();
        else if (key == 'q') requestApplicationQuit();
        else if (key == 'm' && bar_.windowAction) bar_.windowAction(1);
        return;
    }
    ElementContext c{};
    c.vpW = vpW_;
    c.vpH = vpH_;
    c.darkMode = darkMode_;
    c.windowActive = bar_.active();
    c.pointerDown = pointerDown_;
    c.reducedMotion = prefersReducedMotion();
    c.mouse = mouse_;
    c.time = time_;
    using Action = WelcomeScreen::Action;
    switch (welcome_->input(ev,c)) {
        case Action::ImportBrowser: openBrowserProfileImport(welcome_->importSource); break;
        case Action::ImportFile: openBookmarkFileDialog(true); break;
        case Action::Start: finishWelcome(true); break;
        case Action::Skip: finishWelcome(false); break;
        case Action::None: break;
    }
    wakeDisplay();
}

} // namespace safarium
