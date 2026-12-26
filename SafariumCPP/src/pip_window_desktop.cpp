#include "pip_controller.hpp"

#ifndef __APPLE__

namespace safarium {

struct PipWindowController::Impl {
    PipHostCallbacks callbacks;
    PipPlaybackState state;
    PipOverlay overlay;
    bool open = false;
    lg::Rect frame{0, 0, 514, 289};
};

PipWindowController::PipWindowController(PipHostCallbacks callbacks)
    : impl_(std::make_unique<Impl>()) {
    impl_->callbacks = std::move(callbacks);
}

PipWindowController::~PipWindowController() = default;

void PipWindowController::open(const PipPlaybackState& initialState, uintptr_t) {
    impl_->state = initialState;
    const float w = 514.f;
    const float h = std::round(w / initialState.aspectRatio());
    impl_->frame = {0, 0, w, h};
    impl_->overlay.setBounds({0, 0, w, h});
    impl_->overlay.setPlaybackState(initialState);
    impl_->overlay.revealControls(2.4);
    impl_->open = true;
}

void PipWindowController::close(bool) {
    if (!impl_->open) return;
    impl_->open = false;
    if (impl_->callbacks.onWindowDidClose) impl_->callbacks.onWindowDidClose();
}

bool PipWindowController::isOpen() const { return impl_->open; }

void PipWindowController::updatePlaybackState(const PipPlaybackState& state) {
    impl_->state = state;
    impl_->overlay.setPlaybackState(state);
}

void PipWindowController::submitFrame(const PipVideoFrame&) {}
void PipWindowController::submitNativeSurface(int, int, std::shared_ptr<lg::NativeImageSurface>) {}
lg::Rect PipWindowController::windowFrame() const { return impl_->frame; }
PipTuckSide PipWindowController::tuckSide() const { return impl_->overlay.tuckSide(); }
void PipWindowController::setTuckSide(PipTuckSide side) { impl_->overlay.setTuckSide(side); }
void PipWindowController::revealControls(double d) { impl_->overlay.revealControls(d); }
bool PipWindowController::captureNextFrameToPNG(const std::string&) { return false; }

} // namespace safarium

#endif
