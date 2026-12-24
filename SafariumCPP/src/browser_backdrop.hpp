#pragma once

#include "renderer.hpp"

namespace safarium {

inline void configureBrowserBackdrop(lg::BackdropUniforms& backdrop, bool blur, float reveal, float time) {
    backdrop.style = uint32_t(blur ? lg::BackdropStyle::BehindWindowBlur : lg::BackdropStyle::SunsetPhoto);

    // Native blur bypasses the wallpaper shader. The opaque page fill also
    // hides it. Advancing a hidden wallpaper keeps the display link running.
    backdrop.time = !blur && reveal > 0.f ? time : 0.f;
    if (blur) backdrop.darkMode = 0u;
}

} // namespace safarium
