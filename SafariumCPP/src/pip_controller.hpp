#pragma once

#include "image.hpp"
#include "math_types.hpp"
#include "pip_overlay.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace safarium {

struct PipVideoFrame {
    const uint8_t* pixels = nullptr; // Tightly packed top-down RGBA8 (or BGRA8 when bgra == true)
    int width = 0;
    int height = 0;
    bool bgra = false;
    uint64_t seq = 0;
};

struct PipHostCallbacks {
    std::function<void()> onUserClose;       // Close (X): pause video and exit PiP
    std::function<void()> onUserReturnToTab; // Return (pip.exit) or Esc: keep playing, focus tab, exit PiP
    std::function<void()> onTogglePlay;
    std::function<void(double deltaSeconds)> onSeekRelative;
    std::function<void(double targetSeconds)> onSeekAbsolute;
    std::function<void(int pixelW, int pixelH)> onPreferredFrameSizeChanged;
    std::function<void()> onWindowDidClose;
};

// Floating always-on-top Picture-in-Picture window backed by LiquidGlassCPP.
// Renders live video frames as the glass backdrop so Glass Prism HUD controls
// refract and disperse the playing video in real time.
class PipWindowController {
public:
    explicit PipWindowController(PipHostCallbacks callbacks);
    ~PipWindowController();

    PipWindowController(const PipWindowController&) = delete;
    PipWindowController& operator=(const PipWindowController&) = delete;

    void open(const PipPlaybackState& initialState, uintptr_t ownerWindowHandle = 0);
    void close(bool animate = true);
    bool isOpen() const;

    void updatePlaybackState(const PipPlaybackState& state);
    void submitFrame(const PipVideoFrame& frame);
    void submitNativeSurface(int width, int height, std::shared_ptr<lg::NativeImageSurface> surface);

    lg::Rect windowFrame() const;
    PipTuckSide tuckSide() const;
    void setTuckSide(PipTuckSide side);
    void revealControls(double autoHideDelay = 2.4);

    // Captures the next rendered PiP frame to a PNG file (useful for visual/metrology verification).
    bool captureNextFrameToPNG(const std::string& path);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace safarium
