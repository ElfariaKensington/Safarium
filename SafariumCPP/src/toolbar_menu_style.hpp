#pragma once
#include "context_menu.hpp"
#include "glass_button_style.hpp"
#include <cmath>

namespace safarium {

enum class OverlayMaterial { Panel, Menu };

// Translucent dark Liquid Glass for popovers and context menus: preserves background
// colors and shapes through medium-soft popover blur while keeping light ink crisp.
inline void applyDarkOverlayGlass(const lg::ElementContext& ctx, lg::GlassStyleOverride& glass,
                                  OverlayMaterial material) {
    if (!ctx.darkMode) return;
    const bool menu = material == OverlayMaterial::Menu;
    glass.blurMix = lg::clampf(.97f * ctx.optBlur, 0.f, 1.f);
    glass.faceBlack = .06f;
    glass.faceWhite = menu ? .80f : .78f;
    glass.maxLuma = menu ? .46f : .44f;
    glass.saturation = (menu ? 1.50f : 1.48f) * ctx.optSaturation;
    glass.bleedAmount = .30f * ctx.optRefract;
    glass.rimHighlightAmount = (menu ? .34f : .30f) * ctx.optRim;
    glass.fillColor = menu ? lg::Vec4::rgba(.13f, .14f, .17f, .18f)
                           : lg::Vec4::rgba(.12f, .13f, .16f, .19f);
    glass.fillColor->w = lg::clampf(glass.fillColor->w * ctx.optFillAlpha, 0.f, .95f);
}

inline void applyToolbarMenuStyle(lg::ElementContext& ctx, lg::GlassStyleOverride& glass,
                                  OverlayMaterial material = OverlayMaterial::Panel) {
    const bool menu = material == OverlayMaterial::Menu;
    if (!ctx.darkMode) {
        glass.blurMix = lg::clampf(.97f * ctx.optBlur, 0.f, 1.f);
        glass.faceBlack = .18f;
        glass.faceWhite = 1.f;
        glass.maxLuma = 1.f;
        glass.saturation = 1.54f * ctx.optSaturation;
        glass.bleedAmount = .26f * ctx.optRefract;
        glass.rimHighlightAmount = .70f * ctx.optRim;
        glass.fillColor = lg::Vec4::rgba(1.f, 1.f, 1.f, lg::clampf((menu ? .20f : .22f) * ctx.optFillAlpha, 0.f, .95f));
        return;
    }
    applyDarkOverlayGlass(ctx, glass, material);
    ctx.optShadow *= .60f;
    static const auto darkMenu = [] {
        lg::AppCustomization custom;
        custom.theme.textPrimary = lg::Vec4::hex(0xffffff, .96f);
        custom.theme.separator = lg::Vec4::hex(0xffffff, .16f);
        return custom;
    }();
    if (!ctx.custom) ctx.custom = &darkMenu;
}

// The straight border must follow the arrow where it joins the panel.
// Cache only this small segment, using the glass shader's rounded tip
// and smooth union with the horizontal edge in local points.
inline lg::Image arrowHairline(bool down) {
    constexpr int w = 32 * 4, h = 13 * 4;
    std::vector<uint8_t> pixels(w * h * 4);
    for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) {
        const float x = std::abs((i + .5f) / 4 - 16);
        const float y = (j + .5f) / 4 - 12.5f;
        const float edge = std::max(0.f, (x + y + 7) * .5f);
        const float arrow = x < y + 7 ? -4.f : std::hypot(x - edge, y + 7 - edge) - 4;
        const float blend = std::max(0.f, 1 - std::abs(arrow + y) / 4.95f);
        const float d = std::min(arrow, -y) - blend * blend * blend * (4.95f / 6);
        const float coverage = lg::clampf(.5f + 4 * std::min(d, .625f - d), 0, 1);
        pixels[4 * ((down ? h - 1 - j : j) * w + i) + 3] = uint8_t(255 * coverage);
    }
    return lg::Image::fromPixels(w, h, pixels, lg::PixelFormat::PremultipliedRGBA8);
}

inline void finishDarkPopover(const lg::ElementContext& ctx, lg::DrawList& out, size_t first) {
    if (first >= out.glassOverlay.size()) return;
    auto& panel = out.glassOverlay[first];
    if (!panel.darkMode || !panel.menuSurface || panel.shapeCount != 2) return;
    // Match the arrow used by arrowHairline while retaining menuSurface == 1u
    // (all menuSurface overlays now route through the tighter popover blur).
    panel.menuSurface = 1u;
    const float scale = panel.shapes[1].hy / 10.f;
    panel.shapes[1].hx = 10.f * scale;
    panel.mergeSmoothness = 4.95f * scale;
    panel.refractionAmount *= .75f;

    // Dark glass supplies the inner glint only. Use the same continuous
    // corners for the outer hairline, leaving the arrow's base open.
    const auto& body = panel.shapes[0];
    const auto& arrow = panel.shapes[1];
    if (body.hx < 30.f * scale || ctx.optRim <= 0.f) return;
    const float line = .625f * scale;
    const auto box = lg::Rect{body.cx - body.hx, body.cy - body.hy, body.hx*2, body.hy*2}.inset(-line);
    const float left = arrow.cx - 16.f * scale, right = arrow.cx + 16.f * scale;
    const bool down = arrow.radius < -1.5f;
    const float opacity = .58f * (1.f - panel.transparency) * lg::clampf(ctx.optRim, 0.f, 1.f);
    auto stroke = [&](lg::Vec4 clip) {
        out.uiOverlayRects.push_back(lg::makeRectCmd(ctx, box, body.radius + line, {},
            lg::Vec4::hex(0, opacity), line, {}, 0, 0, clip, -1));
    };
    stroke({box.x, box.y, left - box.x, box.h});
    stroke({right, box.y, box.right() - right, box.h});
    stroke({left, down ? box.y : body.cy, right - left, box.h * .5f});
    static const auto upper = arrowHairline(false), lower = arrowHairline(true);
    lg::ImageStyle style;
    style.layer = lg::ImageLayer::Overlay;
    style.opacity = opacity;
    const float y = down ? body.cy + body.hy - .5f * scale : body.cy - body.hy - 12.5f * scale;
    out.drawImage(down ? lower : upper, {left, y, right - left, 13.f * scale}, style);
}

inline lg::PopoverTransform drawToolbarPopover(lg::ElementContext ctx, lg::DrawList& out, lg::Rect box,
                                               lg::Vec2 anchor, float progress, lg::GlassStyleOverride glass = {}) {
    applyToolbarMenuStyle(ctx, glass);
    const auto first = out.glassOverlay.size();
    auto xf = lg::drawFloatingPopover(ctx, out, box, anchor, progress, glass);
    finishDarkPopover(ctx, out, first);
    return xf;
}

// Scope the overrides to the menu draw. Its host and any later light-mode
// frames keep their own appearance, including during a live theme change.
inline lg::ElementContext contextMenuAppearance(lg::ElementContext ctx) {
    if (!ctx.darkMode) return ctx;
    static const auto darkMenu = [] {
        lg::AppCustomization custom;
        lg::ElementContext dark;
        dark.darkMode = true;
        applyDarkOverlayGlass(dark, custom.globalGlass, OverlayMaterial::Menu);
        custom.globalGlass.cornerRadius = 13.f;
        custom.globalGlass.rimHighlightAmount = .28f;
        custom.theme.textPrimary = lg::Vec4::hex(0xffffff, .85f);
        custom.theme.separator = lg::Vec4::hex(0xffffff, .16f);
        return custom;
    }();
    ctx.optShadow *= .68f;
    if (!ctx.custom) ctx.custom = &darkMenu;
    return ctx;
}

// A picker is drawn by its parent button. Apply the menu appearance to
// just its dropdown layer, leaving the button and the sheet underneath alone.
inline void finishMenuOverlays(const lg::ElementContext& ctx, lg::DrawList& out) {
    const auto menu = static_cast<uint8_t>(lg::DrawList::OverlayLayer::Menu);
    const auto borderStart = out.uiOverlayRects.size();
    const size_t count = out.overlayStarts.size();
    for (size_t i = 0; i < count; ++i) {
        const auto& start = out.overlayStarts[i];
        if (start.priority != menu || start.glass >= out.glassOverlay.size()) continue;
        const auto end = i + 1 < count ? out.overlayStarts[i + 1] :
            lg::DrawList::OverlayStart{out.glassOverlay.size(), borderStart, out.texts.size()};
        if (start.glass == end.glass) continue;
        auto& panel = out.glassOverlay[start.glass];
        if (!panel.darkMode || !panel.menuSurface || panel.shapeCount != 1) continue;
        lg::ElementContext darkCtx = ctx;
        darkCtx.darkMode = true;
        const auto appearance = contextMenuAppearance(darkCtx);
        if (appearance.custom) lg::applyGlassOverride(panel, appearance.custom->globalGlass);
        panel.shadowAlpha = .235f * ctx.optShadow;
        panel.darkMode = 1;
        for (size_t j = start.texts; j < std::min(end.texts, out.texts.size()); ++j) {
            auto& text = out.texts[j];
            if (text.tier == 2 && text.color.x == 0 && text.color.y == 0 && text.color.z == 0)
                text.color = lg::Vec4::hex(0xffffff, text.color.w);
        }
        for (size_t j = start.rects; j < std::min(end.rects, borderStart); ++j) {
            auto& rect = out.uiOverlayRects[j];
            if (rect.h == 1 && rect.radius == 0 && rect.w > 22 && rect.isCircleOrSoft < 0)
                rect.fillColor = lg::Vec4::hex(0xffffff, .16f);
        }
        // The contact line is strongest on the vertical sides. Preserve
        // the glass highlight across the top and bottom.
        const auto& body = panel.shapes[0];
        if (body.hy > 8 && ctx.optRim > 0 && !panel.transparency) {
            const lg::Rect box{body.cx - body.hx, body.cy - body.hy, 2 * body.hx, 2 * body.hy};
            const lg::DrawList::ScopedOverlayGroup group(out, lg::DrawList::OverlayLayer::Menu);
            out.uiOverlayRects.push_back(lg::makeRectCmd(ctx, box, body.radius, {},
                lg::Vec4::hex(0, .64f), .5f, {}, 0, 0, {box.x, box.y + 8, box.w, box.h - 16}, -1));
        }
    }
}

inline float measureContextMenuWidth(const lg::ContextMenu& menu,
                                     std::vector<lg::ContextMenu::Item>& items,
                                     lg::Renderer* renderer = nullptr,
                                     float minWidth = 96.f,
                                     float maxWidth = 320.f) {
    // A headless renderer can exist before its font faces are ready.
    const auto textWidth = [renderer](const std::string& text, float size, lg::FontWeight weight,
                                      float averageAdvance = .54f) {
        if (text.empty()) return 0.f;
        if (renderer) {
            const float measured = renderer->measureTextWidth(text, size, weight);
            if (measured > 0.f && std::isfinite(measured)) return measured;
        }
        return float(text.size()) * (size * averageAdvance);
    };
    bool anyChecked = false;
    for (const auto& it : items) {
        if (!it.hidden && !it.isSeparator() && (it.checked || it.mixed || !it.offSymbol.empty())) {
            anyChecked = true;
            break;
        }
    }
    const bool stateColumn = menu.style.showsStateColumn && anyChecked;
    const bool showsImages = menu.style.showsImages;
    float width = minWidth;
    for (auto& item : items) {
        if (item.hidden || item.isSeparator()) continue;
        if (!item.children.empty() && !item.picker) {
            item.submenuWidth = measureContextMenuWidth(menu, item.children, renderer, minWidth, maxWidth);
        }
        const float indent = float(std::max(0, item.indentationLevel)) * std::max(0.f, menu.style.indentWidth);
        const float iconOrigin = (stateColumn ? 14.f : 0.f) + indent;
        const bool hasImage = item.imageVisible.value_or(showsImages);
        float labelLeft = iconOrigin + 14.f;
        if (hasImage && item.artwork) labelLeft = iconOrigin + 36.f;
        else if (hasImage && item.reserveIcon) labelLeft = iconOrigin + 35.f;
        else if (hasImage && !item.symbol.empty()) labelLeft = iconOrigin + (item.prominent ? 38.f : 35.f);

        const auto weight = item.isSectionHeader ? lg::FontWeight::Semibold : menu.style.fontWeight;
        float labelW = textWidth(item.label, menu.style.fontSize, weight);
        if (!item.subtitle.empty()) {
            const float subW = textWidth(item.subtitle, menu.style.subtitleSize, lg::FontWeight::Regular);
            labelW = std::max(labelW, subW);
        }

        float rightPad = item.children.empty() ? 24.f : 40.f;
        if (!item.badge.empty()) {
            const float bW = textWidth(item.badge, menu.style.subtitleSize, lg::FontWeight::Medium, .60f);
            rightPad += std::ceil(std::max(bW + 10.f, menu.style.subtitleSize + 4.f)) + 8.f;
        }
        if (item.shortcut.key != 0 || !item.shortcut.label.empty()) {
            const std::string sc = item.shortcut.display();
            const float scW = textWidth(sc, menu.style.fontSize, weight, .55f);
            rightPad += 16.f + std::ceil(scW);
        }
        width = std::max(width, labelLeft + std::ceil(labelW) + rightPad);
    }
    return lg::clampf(width, minWidth, maxWidth);
}

inline void openWebMenu(lg::ContextMenu& menu, std::vector<lg::ContextMenu::Item> items,
                        lg::Vec2 point, lg::Vec2 viewport, bool dark, lg::Renderer* renderer,
                        bool atPointer = true) {
    // Size context menus adaptively to their actual items in both light and dark modes.
    lg::ElementContext appearance{};
    appearance.darkMode = dark;
    applyToolbarMenuStyle(appearance, menu.glassStyle, OverlayMaterial::Menu);
    const auto saved = menu.style;
    if (dark) {
        menu.style.indentWidth = .5f;
        menu.style.disabledTextColor = lg::Vec4::hex(0xffffff, .24f);
        for (auto& item : items) {
            if (!item.isSeparator()) item.indentationLevel = 1;
        }
    }
    const float width = measureContextMenuWidth(menu, items, renderer, 178.f);
    menu.open(point, std::move(items), viewport.x, viewport.y, atPointer, width);
    menu.style = saved;
}

} // namespace safarium
