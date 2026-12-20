#pragma once

#include "platform.hpp"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace safarium {

// Coordinates are window-local points with a top-left origin. The generated
// events never enter the OS event queue; the host dispatches them locally.
struct TrackpadReplaySequence {
    double interval = 1.0 / 120.0;
    std::vector<lg::InputEvent> events;
};

std::optional<TrackpadReplaySequence> trackpadScrollEvents(const std::string& spec, lg::Rect target);
std::optional<TrackpadReplaySequence> trackpadPinchEvents(const std::string& spec, lg::Rect target);

class TrackpadReplay {
public:
    std::function<void(const lg::InputEvent&)> onEvent;
    bool startScroll(const std::string& spec, lg::Rect target);
    bool startPinch(const std::string& spec, lg::Rect target);
    void tick(double dt);
    void cancel();
    bool active() const { return next_ < sequence_.events.size(); }

private:
    bool start(std::optional<TrackpadReplaySequence> sequence);
    TrackpadReplaySequence sequence_;
    size_t next_ = 0;
    uint64_t generation_ = 0;
    double elapsed_ = 0;
};

} // namespace safarium
