#pragma once

#include "platform.hpp"

namespace safarium {

// X11 Button4 through Button7 already carry a distance in logical pixels.
// They are still discrete wheels. Marking them precise would route them
// through the trackpad gesture and momentum handlers.
inline bool scrollUsesPoints(const lg::InputEvent& event) {
#ifdef __linux__
    if (event.phase == lg::ScrollPhase::Unspecified) return true;
#endif
    return event.precise;
}

} // namespace safarium
