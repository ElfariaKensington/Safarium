#pragma once
#include "context_menu.hpp"

namespace safarium {

// Keep the toolbar menu and its settings panel on the same adaptive material.
inline void applyToolbarMenuStyle(lg::ElementContext& ctx, lg::GlassStyleOverride& glass) {
    if (!ctx.darkMode) return;
    glass.faceBlack = .075f;
    glass.faceWhite = .58f;
    glass.maxLuma = .29f;
    glass.fillColor = lg::Vec4::rgba(.14f, .145f, .16f, .34f);
    static const auto darkMenu = [] {
        lg::AppCustomization custom;
        custom.theme.textPrimary = lg::Vec4::hex(0xffffff);
        return custom;
    }();
    if (!ctx.custom) ctx.custom = &darkMenu;
}

} // namespace safarium
