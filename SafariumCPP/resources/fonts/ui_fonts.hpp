#pragma once

#include "appearance.hpp"
#include "safarium_ui_fonts.hpp"
#include <stdexcept>

namespace safarium {
inline void configureUI() {
    using namespace safarium::embedded_font;
    lg::setDefaultMaterialStyle(lg::MaterialStyle::Vibrant);
    if (!lg::setEmbeddedFonts({
            {Inter_Regular_otf, Inter_Medium_otf, Inter_SemiBold_otf, Inter_Bold_otf},
            NotoSansSymbols2_Regular_ttf, L"Inter", L"Noto Sans Symbols 2"}))
        throw std::runtime_error("Unable to register the embedded UI fonts");
}
} // namespace safarium
