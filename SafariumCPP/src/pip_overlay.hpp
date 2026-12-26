#pragma once

#include "elements.hpp"
#include <array>
#include <functional>
#include <optional>
#include <string>

namespace safarium {

// Optical Glass Prism configuration for LiquidGlassCPP controls overlaid on live video.
// Uses only public LiquidGlassCPP GlassCmdGPU fields (refraction, bevel height, chromatic
// spectral dispersion, clarity blur, rim Fresnel glint, bleed, and interactive HDR sheen).
struct PipGlassPrismConfig {
    enum class Surface {
        PlayLens,     // Large center circular Play/Pause lens (64 pt @ default size)
        SkipLens,     // Medium circular -10s / +10s lenses (48 pt)
        CornerLens,   // Small top-left Close / top-right Return lenses (34 pt)
        ScrubberPill, // Full-width bottom scrubber capsule (34 pt height)
        TuckTab,      // Screen-edge stashed handle tab with chevron
    };

    float refractionAmount = 26.0f;
    float refractionHeight = 14.0f;
    float dispersion = 2.0f;
    float blurMix = 0.14f;
    float saturation = 1.24f;
    float faceWhite = 0.96f;
    float faceBlack = 0.035f;
    float maxLuma = 0.90f;
    float rimHighlightAmount = 0.18f;
    float rimSpreadRad = 1.72f;
    float bleedAmount = 0.36f;
    float shadowOffsetY = 2.0f;
    float shadowBlur = 10.0f;
    float shadowAlpha = 0.28f;
    lg::Vec4 fillColor = lg::Vec4::rgba(0.11f, 0.11f, 0.13f, 0.36f);
    lg::Vec4 tintColor = lg::Vec4::rgba(0.0f, 0.0f, 0.0f, 0.0f);
    float hdrHoverShine = lg::GlassShine::defaults(true).hover;
    float hdrPressShine = lg::GlassShine::defaults(true).press;
    float hdrMaxHeadroom = 2.0f;
    float hdrRestingExposure = 1.0f;
    float hdrRestingRimStrength = 0.0f;

    static PipGlassPrismConfig preset(Surface surface);

    // Builds a ready-to-render LiquidGlassCPP command with this prism configuration.
    lg::GlassCmdGPU makeCmd(const lg::ElementContext& ctx, lg::Rect rect, float radius,
                            float opacity, float hoverAmt = 0.f, float pressAmt = 0.f,
                            float scale = 1.f, lg::Vec4 clip = {}) const;
};

struct PipPlaybackState {
    double currentTime = 0.0;
    double duration = 0.0;
    bool paused = true;
    bool muted = false;
    bool liveStream = false;
    float naturalWidth = 16.0f;
    float naturalHeight = 9.0f;

    float aspectRatio() const {
        if (naturalWidth > 1.f && naturalHeight > 1.f) {
            return std::clamp(naturalWidth / naturalHeight, 0.4f, 3.5f);
        }
        return 16.0f / 9.0f;
    }
    double progress() const {
        if (liveStream || !std::isfinite(duration) || duration <= 0.001) return 0.0;
        return std::clamp(currentTime / duration, 0.0, 1.0);
    }
};

// Apple macOS PiP time format: elapsed "0:02", remaining "−116:09" (total minutes:seconds).
std::string formatPipElapsedTime(double seconds);
std::string formatPipRemainingTime(double currentTime, double duration);

enum class PipTuckSide : uint8_t { None = 0, Left = 1, Right = 2 };

struct PipHudLayout {
    float cornerRadius = 26.0f;
    float pad = 8.0f;
    lg::Rect closeButton{};
    lg::Rect returnButton{};
    lg::Rect back10{};
    lg::Rect play{};
    lg::Rect forward10{};
    lg::Rect pill{};
    lg::Rect elapsedLabel{};
    lg::Rect remainingLabel{};
    lg::Rect scrubTrack{};
    lg::Rect scrubHitRect{};
    bool showSkipButtons = true;
    bool showScrubber = true;
    bool showTimes = true;

    static PipHudLayout compute(lg::Rect bounds, bool liveStream = false);
};

class PipOverlay {
public:
    enum class Part : uint8_t {
        None = 0,
        Close,
        ReturnToTab,
        Back10,
        Play,
        Forward10,
        Scrub,
        Pill,
        TuckTab,
    };

    std::function<void()> onClose;
    std::function<void()> onReturnToTab;
    std::function<void()> onTogglePlay;
    std::function<void(double deltaSeconds)> onSeekRelative;
    std::function<void(double targetSeconds)> onSeekAbsolute;
    std::function<void()> onUntuck;

    bool reducedMotion = false;

    void setBounds(lg::Rect bounds) { bounds_ = bounds; }
    lg::Rect bounds() const { return bounds_; }

    void setPlaybackState(const PipPlaybackState& state);
    const PipPlaybackState& playbackState() const { return state_; }

    void setTuckSide(PipTuckSide side);
    PipTuckSide tuckSide() const { return tuckSide_; }

    // Reveal HUD controls (e.g. on window open or pointer entry) and arm auto-hide.
    void revealControls(double autoHideDelay = 2.4);
    void hideControlsImmediately();

    bool controlsVisible() const { return chromeOpacity_ > 0.01f; }
    float chromeOpacity() const { return chromeOpacity_; }
    bool isScrubbing() const { return scrubbing_; }
    bool isAnimating() const;

    // True if point lies over an interactive HUD control (so dragging the window won't steal it).
    bool hitControl(lg::Vec2 point) const;
    Part hitTest(lg::Vec2 point) const;

    // Handles pointer/keyboard events in PiP-window local top-down points.
    // Returns true when an interactive HUD control consumed the event.
    bool input(const lg::InputEvent& event);
    void tick(float dt);

    // Draws either the tucked chevron prism handle or the full video HUD glass prism overlay.
    void draw(const lg::ElementContext& ctx, lg::DrawList& out) const;

private:
    static constexpr size_t kPartCount = 9;

    struct Tween {
        float value = 0.f, start = 0.f, target = 0.f, elapsed = 0.f, duration = 0.f;
        void set(float dst, float seconds, bool reduced);
        void step(float dt);
        bool active() const { return value != target; }
    };

    lg::Rect bounds_{0, 0, 514, 289};
    PipPlaybackState state_{};
    PipTuckSide tuckSide_ = PipTuckSide::None;

    double time_ = 0.0;
    std::optional<double> autoHideAt_;
    Tween chrome_{0.f, 0.f, 0.f, 0.f, 0.f};
    float chromeOpacity_ = 0.f;

    bool pointerInside_ = false;
    lg::Vec2 lastPointer_{-1000.f, -1000.f};
    Part hovered_ = Part::None;
    Part captured_ = Part::None;
    bool captureArmed_ = false;
    bool scrubbing_ = false;
    double scrubProgress_ = 0.0;

    std::array<float, kPartCount> hoverAnim_{};
    std::array<float, kPartCount> pressAnim_{};
    std::array<lg::GlassInteractionState, kPartCount> interactions_{};

    PipHudLayout currentLayout() const;
    lg::Rect partRect(const PipHudLayout& layout, Part part) const;
    void scheduleAutoHide(double delay);
    void seekAt(const PipHudLayout& layout, float x);
};

} // namespace safarium
