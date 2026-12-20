#pragma once

#include "elements.hpp"
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace safarium {

struct VideoState {
    double currentTime = 0, duration = 0;
    bool paused = true, muted = false;
    double volume = 1;
    float cornerRadius = 0, clipTop = 0, clipBottom = 0;
    static std::optional<VideoState> parse(const std::string& json);
};
std::string formatVideoTime(double seconds);

struct VideoHudLayout {
    lg::Rect hide, fullscreen, pip, back10, play, forward10, pill, volumeButton,
             currentLabel, durationLabel, scrubTrack, volumePopover, volumeTrack;
    bool showFullscreen = false, showTimes = false;
    static VideoHudLayout compute(lg::Rect frame, bool resting);
};

// Dormant until the host supplies the same per-video viewport telemetry used
// by the original native overlay. Rectangles are in window coordinates.
class VideoOverlay {
public:
    using Command = std::function<void(const std::string& tabID, const std::string& videoID,
                                       const std::string& command, std::optional<double> value)>;
    Command onVideoCommand;
    bool reducedMotion = false;
    void setActiveTab(std::string tabID);
    void clearTab(const std::string& tabID);
    void clear();
    void updateVideo(const std::string& tabID, const std::string& videoID, const std::string& stateJSON,
                     lg::Rect rect, bool visible);
    void setViewport(lg::Rect viewport) { viewport_ = viewport; }
    bool input(const lg::InputEvent&);
    void tick(float dt);
    void draw(const lg::ElementContext&, lg::DrawList&) const;
    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect viewport) {
        setViewport(viewport); draw(ctx, out);
    }
    size_t videoCount() const { return huds_.size(); }
    size_t visibleCount() const;
    std::optional<lg::Rect> videoFrame(const std::string& tabID, const std::string& videoID) const;
    bool videoVisible(const std::string& tabID, const std::string& videoID) const;

private:
    enum class Part { None, Canvas, Hide, Fullscreen, Pip, Back10, Play, Forward10, Pill, Scrub, Mute, VolumeSlider };
    struct Tween {
        float value = 1, start = 1, target = 1, elapsed = 0, duration = 0;
        void set(float destination, float seconds, bool reduced);
        void step(float dt);
    };
    struct Hud {
        std::string tab, video;
        VideoState state;
        lg::Rect frame;
        bool visible = true, hoveringHUD = false, hoveringControl = false;
        bool hoveringVolIcon = false, hoveringVolPop = false, scrubbing = false, draggingVolume = false;
        bool manualHidden = false, chromeHidden = false;
        double progress = 0, volume = 1;
        std::optional<double> autoHideAt, volumeCloseAt;
        Tween chrome, secondary, popover{0, 0, 0};
        Part hovered = Part::None;
        bool resting() const;
    };
    std::vector<Hud> huds_;
    std::string activeTab_;
    struct Capture { std::string tab, video; Part part; bool armed = true; };
    std::optional<Capture> capture_;
    lg::Rect viewport_{};
    double time_ = 0;
    Hud* find(const std::string& tabID, const std::string& videoID);
    const Hud* find(const std::string& tabID, const std::string& videoID) const;
    bool visible(const Hud&) const;
    lg::Rect visibleRect(const Hud&) const;
    Hud* underPointer(lg::Vec2);
    Part hit(const Hud&, lg::Vec2) const;
    lg::Rect partRect(const Hud&, Part) const;
    void resetCapture();
    void showChrome(Hud&, bool show);
    void setManualHidden(Hud&, bool hidden);
    void scheduleAutoHide(Hud&, double delay);
    void updatePopover(Hud&);
    void updateResting(Hud&);
    void updateHover(Hud&, bool inside, lg::Vec2 mouse, bool moved);
    void emit(const Hud&, const std::string&, std::optional<double> value = {});
    void seek(Hud&, lg::Vec2);
    void volume(Hud&, lg::Vec2);
};

} // namespace safarium
