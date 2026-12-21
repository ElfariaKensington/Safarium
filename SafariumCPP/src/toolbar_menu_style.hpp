#pragma once
#include "context_menu.hpp"

namespace safarium {

enum class OverlayMaterial { Panel, Menu };

// Decode the PQ references relative to 203 nit white. After the glass shader's
// luminance compression a white page should give ~15 nits for a panel
// and ~40 nits for a menu. Keep the sampled hue over colored chrome.
inline void applyDarkOverlayGlass(const lg::ElementContext& ctx, lg::GlassStyleOverride& glass,
                                  OverlayMaterial material) {
    if (!ctx.darkMode) return;
    const bool menu = material == OverlayMaterial::Menu;
    glass.faceBlack = menu ? .116f : .11f;
    glass.faceWhite = menu ? 1.f : .64f;
    glass.maxLuma = menu ? .412f : .285f;
    glass.saturation = (menu ? 1.42f : 1.33f) * ctx.optSaturation;
    glass.rimHighlightAmount = (menu ? .29f : .22f) * ctx.optRim;
    glass.fillColor = menu ? lg::Vec4::rgba(.24f, .255f, .29f, .25f)
                           : lg::Vec4::rgba(.15f, .16f, .208f, .34f);
    glass.fillColor->w = lg::clampf(glass.fillColor->w * ctx.optFillAlpha, 0.f, .95f);
}

inline void applyToolbarMenuStyle(lg::ElementContext& ctx, lg::GlassStyleOverride& glass,
                                  OverlayMaterial material = OverlayMaterial::Panel) {
    if (!ctx.darkMode) return;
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
    // Use the shorter popover blur so the page color stays near the
    // bottom of the toolbar. Match the arrow used by arrowHairline.
    panel.menuSurface = 2u;
    const float scale = panel.shapes[1].hy / 10.f;
    panel.shapes[1].hx = 10.f * scale;
    panel.mergeSmoothness = 4.95f * scale;
    panel.refractionAmount *= .25f;
    panel.bleedAmount *= .5f;

    // Dark glass supplies the inner glint only. Use the same continuous
    // corners for the outer hairline, leaving the arrow's base open.
    const auto& body = panel.shapes[0];
    const auto& arrow = panel.shapes[1];
    if (body.hx < 30.f * scale || ctx.optRim <= 0.f) return;
    const float line = .625f * scale;
    const auto box = lg::Rect{body.cx - body.hx, body.cy - body.hy, body.hx*2, body.hy*2}.inset(-line);
    const float left = arrow.cx - 16.f * scale, right = arrow.cx + 16.f * scale;
    const bool down = arrow.radius < -1.5f;
    const float opacity = .85f * (1.f - panel.transparency) * lg::clampf(ctx.optRim, 0.f, 1.f);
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
        custom.globalGlass.rimHighlightAmount = .19f;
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
    if (!ctx.darkMode) return;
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
        if (!panel.menuSurface || panel.shapeCount != 1) continue;
        const auto appearance = contextMenuAppearance(ctx);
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

inline void openWebMenu(lg::ContextMenu& menu, std::vector<lg::ContextMenu::Item> items,
                        lg::Vec2 point, lg::Vec2 viewport, bool dark, lg::Renderer* renderer) {
    if (!dark) {
        menu.open(point, std::move(items), viewport.x, viewport.y);
        return;
    }
    // Account for the glyph atlas padding in the leading inset and grow
    // beyond the compact width for longer commands.
    const auto saved = menu.style;
    menu.style.indentWidth = .5f;
    menu.style.disabledTextColor = lg::Vec4::hex(0xffffff, .24f);
    float width = 178.f;
    for (auto& item : items) {
        if (item.isSeparator()) continue;
        item.indentationLevel = 1;
        if (renderer) {
            const float label = renderer->measureTextWidth(item.label, menu.style.fontSize, menu.style.fontWeight);
            width = std::max(width, std::ceil(label) + (item.children.empty() ? 34.f : 50.f));
        }
    }
    menu.open(point, std::move(items), viewport.x, viewport.y, true, width);
    menu.style = saved;
}

} // namespace safarium
