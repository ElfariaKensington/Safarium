#pragma once

#include "platform.hpp"
#include <cmath>

namespace safarium {

// SafariumApp converts unphased mouse ticks to system points before
// dispatch. Precision gestures already supply points on every platform.
inline bool scrollUsesPoints(const lg::InputEvent& event) {
    return event.precise || event.phase == lg::ScrollPhase::Unspecified;
}

// AppKit can already swap the axes for Shift. Other hosts leave the
// original vertical delta in place. Keep real touch gestures on their route.
inline bool isShiftWheel(const lg::InputEvent& event) {
    return event.type == lg::InputEvent::Scroll && event.shift && !event.ctrl && !event.cmd && !event.alt &&
           (event.phase == lg::ScrollPhase::Unspecified || event.inferredWheelPhase);
}

inline void orientShiftWheel(lg::InputEvent& event) {
    if (!isShiftWheel(event)) return;
    if (!event.dx) event.dx = event.dy;
    event.dy = 0;
}

// Win32 promotes rapid wheel messages to a phased pixel stream. Only
// continue a previously discrete burst, never a fresh precision gesture.
// Fractional detents and real contact phases stay on the touchpad route.
inline bool continuesDiscreteWheel(const lg::InputEvent& event) {
    if (!event.inferredWheelPhase || !event.precise || event.type != lg::InputEvent::Scroll)
        return false;
    if (event.phase == lg::ScrollPhase::Began || event.phase == lg::ScrollPhase::Ended)
        return !event.dx && !event.dy;
    return event.phase == lg::ScrollPhase::Changed &&
           std::fmod(event.dx, 40.f) == 0 && std::fmod(event.dy, 40.f) == 0;
}

} // namespace safarium
