#pragma once

#include "renderer.hpp"

namespace safarium {

// Local desktop builds use a separate blur flag. Current LiquidGlassCPP
// expresses the same native material as a backdrop style.
template<class Style = lg::BackdropStyle, class Uniforms>
void configureBrowserBackdrop(Uniforms& backdrop, bool blur, float reveal, float time) {
    if constexpr (requires { backdrop.windowBlur; }) {
        backdrop.style = uint32_t(Style::PureSurface);
        backdrop.windowBlur = blur ? 1.f : 0.f;
    } else {
        // Earlier desktop headers called shader mode 3 PureSurface. Keep
        // that same underlay at the antialiased edges of the page fill.
        backdrop.style = uint32_t(blur ? Style::BehindWindowBlur : Style::SunsetPhoto);
    }

    // Native blur bypasses the wallpaper shader. The opaque page fill also
    // hides it. Advancing a hidden wallpaper keeps the display link running.
    backdrop.time = !blur && reveal > 0.f ? time : 0.f;
    if (blur) backdrop.darkMode = 0u;
}

} // namespace safarium
