#pragma once

#include "platform.hpp"
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace safarium::test {

// Only the live-test executable uses this host. A fixture can intercept an
// individual service without changing native state or opening a system panel.
class HeadlessPlatform : public lg::PlatformApp {
public:
    void setReducedMotion(bool reduced) {
        preferences_ = lg::SystemPreferences{.reduceMotion = reduced};
        onSystemPreferencesChanged(*preferences_);
    }
    const lg::SystemPreferences& systemPreferences() const {
        return preferences_ ? *preferences_ : PlatformApp::systemPreferences();
    }
    bool prefersReducedMotion() const { return systemPreferences().reduceMotion.value_or(false); }

    void setDisplayHeadroom(float value) {
        headroom_ = value;
        onDisplayHeadroomChanged(value);
    }
    float displayHeadroom() const { return headroom_.value_or(PlatformApp::displayHeadroom()); }

    std::function<bool(std::shared_ptr<lg::PlatformApp>, lg::WindowKind)> onOpenWindow;
    bool openWindow(std::shared_ptr<lg::PlatformApp> child, lg::WindowKind kind = lg::WindowKind::Independent) {
        if (onOpenWindow) return onOpenWindow(std::move(child), kind);
        return PlatformApp::openWindow(std::move(child), kind);
    }

    struct WindowState {
        std::string title;
        float height = 0;
        bool activated = false;
        lg::WindowResizeOptions resize;
    };
    std::optional<WindowState> recordedWindow;
    bool resizeWindowContent(float width, float height, bool animated = false, bool preserveTop = true) {
        if (!recordedWindow) return PlatformApp::resizeWindowContent(width, height, animated, preserveTop);
        recordedWindow->height = height;
        recordedWindow->resize = {animated, preserveTop};
        setViewport(width, height);
        return true;
    }
    bool setWindowTitle(const std::string& title) {
        if (!recordedWindow) return PlatformApp::setWindowTitle(title);
        recordedWindow->title = title;
        return true;
    }
    bool activateWindow(bool bringToFront = true) {
        if (!recordedWindow) return PlatformApp::activateWindow(bringToFront);
        recordedWindow->activated = true;
        return true;
    }

    struct FilePanel {
        lg::FileDialogOptions options;
        lg::FileDialogCompletion reply;
    };
    std::optional<FilePanel> filePanel;
    bool showFileDialog(lg::FileDialogOptions options, lg::FileDialogCompletion reply) {
        if (!filePanel) return PlatformApp::showFileDialog(std::move(options), std::move(reply));
        if (filePanel->reply || !reply) return false;
        *filePanel = {std::move(options), std::move(reply)};
        return true;
    }
    bool fileDialogPending() const { return filePanel ? bool(filePanel->reply) : PlatformApp::fileDialogPending(); }
    bool cancelFileDialog() {
        if (!filePanel) return PlatformApp::cancelFileDialog();
        auto reply = std::exchange(filePanel->reply, {});
        if (!reply) return false;
        reply({lg::FileDialogStatus::Cancelled, {}, {}});
        return true;
    }

    struct Authentication {
        lg::DeviceAuthCompletion device;
        lg::DeviceAuthCompletion password;
        std::string submitted;
    };
    std::optional<Authentication> authentication;
    bool requestDeviceAuth(lg::DeviceAuthRequest request, lg::DeviceAuthCompletion reply) {
        if (!authentication) return PlatformApp::requestDeviceAuth(std::move(request), std::move(reply));
        if (authentication->device || !reply) return false;
        authentication->device = std::move(reply);
        return true;
    }
    bool deviceAuthPending() const {
        return authentication ? bool(authentication->device) : PlatformApp::deviceAuthPending();
    }
    bool cancelDeviceAuth() {
        if (!authentication) return PlatformApp::cancelDeviceAuth();
        return bool(std::exchange(authentication->device, {}));
    }
    bool verifyCurrentUserPassword(std::string value, lg::DeviceAuthCompletion reply) {
        if (!authentication) return PlatformApp::verifyCurrentUserPassword(std::move(value), std::move(reply));
        if (authentication->password || !reply) return false;
        authentication->submitted = std::move(value);
        authentication->password = std::move(reply);
        return true;
    }
    bool passwordVerificationPending() const {
        return authentication ? bool(authentication->password) : PlatformApp::passwordVerificationPending();
    }
    bool cancelPasswordVerification() {
        if (!authentication) return PlatformApp::cancelPasswordVerification();
        return bool(std::exchange(authentication->password, {}));
    }

    std::function<lg::FrameSubmissionResult(lg::FrameSubmissionOptions)> onFrame;
    lg::FrameSubmissionResult requestImmediateFrame(lg::FrameSubmissionOptions options = {},
                                                     lg::FrameSubmissionCompletion done = {}) {
        if (!onFrame) return PlatformApp::requestImmediateFrame(options, std::move(done));
        auto result = onFrame(options);
        if (done) done(result);
        return result;
    }

private:
    std::optional<lg::SystemPreferences> preferences_;
    std::optional<float> headroom_;
};

} // namespace safarium::test
