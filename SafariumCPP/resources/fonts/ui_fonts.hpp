#pragma once

#include "appearance.hpp"
#if !defined(__APPLE__)
#include "safarium_ui_fonts.hpp"
#endif
#include <stdexcept>

namespace safarium {
inline void configureUI() {
    lg::setDefaultMaterialStyle(lg::MaterialStyle::Vibrant);
#if !defined(__APPLE__)
    using namespace safarium::embedded_font;
    if (!lg::setEmbeddedFonts({
            {Inter_Regular_otf, Inter_Medium_otf, Inter_SemiBold_otf, Inter_Bold_otf},
            NotoSansSymbols2_Regular_ttf, L"Inter", L"Noto Sans Symbols 2"}))
        throw std::runtime_error("Unable to register the embedded UI fonts");
#endif
}
} // namespace safarium
