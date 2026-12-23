#include "customize_sheet.hpp"
#include "safarium_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <chrono>

namespace safarium {
using namespace lg;
namespace {
using Item = ToolbarItem;

double dragTime() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
constexpr double removalDelay = .22;

constexpr Item firstItems[] = {
    Item::sidebar, Item::backForward, Item::share, Item::newTab, Item::tabOverview,
    Item::startPage, Item::home, Item::history, Item::bookmarks, Item::zoom, Item::reload,
    Item::settings, Item::print, Item::webInspector, Item::privacyReport, Item::downloads,
    Item::addressBar
};

float itemWidth(Item item) {
    switch (item) {
        case Item::addressBar: return 248;
        case Item::backForward: return 86;
        case Item::flexibleSpace: return 88;
        case Item::fixedSpace: return 64;
        default: return 82;
    }
}

Vec4 clipOf(Rect rect) {
    return {rect.x, rect.y, rect.w, rect.h};
}

Vec4 ink(bool dark, float alpha = 1) {
    return Vec4::hex(dark ? 0xFFFFFF : 0x242424, alpha);
}

void dashedBox(const ElementContext& c, DrawList& out, Rect r, Vec4 stroke, Vec4 clip) {
    constexpr float dash = 3, stride = 5;
    for (float x = r.x + 4; x < r.right() - 4; x += stride) {
        float w = std::min(dash, r.right() - 4 - x);
        out.uiOverlayRects.push_back(makeRectCmd(c, {x, r.y, w, 1}, 0, stroke, {}, 0, {}, 0, 0, clip));
        out.uiOverlayRects.push_back(makeRectCmd(c, {x, r.bottom() - 1, w, 1}, 0, stroke, {}, 0, {}, 0, 0, clip));
    }
    for (float y = r.y + 4; y < r.bottom() - 4; y += stride) {
        float h = std::min(dash, r.bottom() - 4 - y);
        out.uiOverlayRects.push_back(makeRectCmd(c, {r.x, y, 1, h}, 0, stroke, {}, 0, {}, 0, 0, clip));
        out.uiOverlayRects.push_back(makeRectCmd(c, {r.right() - 1, y, 1, h}, 0, stroke, {}, 0, {}, 0, 0, clip));
    }
}

} // namespace

void CustomizeSheet::open(bool reduced) {
    clearPress();
    paletteOffset_ = 0;
    open_ = true;
    reduced_ = reduced;
    reveal_.animateTo(1.f, {.36f, Animation::timingCurve(.22f, 1, .36f, 1)}, reduced_);
}

void CustomizeSheet::dismiss(bool immediate) {
    clearPress();
    open_ = false;
    reveal_.animateTo(0.f, {.24f, Animation::timingCurve(.40f, 0, 1, 1)}, immediate || reduced_);
}

void CustomizeSheet::tick(float dt, bool reduced) {
    reduced_ = reduced;
    if (reduced) reveal_.snap(open_ ? 1.f : 0.f);
    else reveal_.tick(dt);
    if (press_.dragging && press_.tile.extension) {
        resistance_.tick(reduced ? 1.f : dt);
        const bool marked = press_.fromToolbar && press_.outsideSince &&
                            dragTime() - *press_.outsideSince >= removalDelay;
        if (marked != marked_) {
            marked_ = marked;
            cue_.animateTo(marked ? 1.f : 0.f, {.14f, Animation::timingCurve(0, 0, .58f, 1)}, reduced);
        }
        lift_.tick(dt);
        cue_.tick(dt);
    }
    if (removal_.running()) {
        if (reduced) removal_.snap(1.f);
        else removal_.tick(dt);
        if (!removal_.running()) removed_ = {};
    }
}

Vec2 CustomizeSheet::dragCenter() const {
    if (!press_.fromToolbar || !press_.tile.extension) return pointer_;
    const auto start = press_.origin - press_.offset;
    const Rect home{start.x - 18, start.y - 18, 36, 36};
    auto center = resistance_.frame(home, toolbar_, press_.origin, pointer_).center();
    center.x = clampf(center.x, 20, toolbar_.w - 20);
    return center;
}

void CustomizeSheet::clearPress() {
    if (press_.dragging) {
        if (press_.tile.native && dragNative) dragNative({}, {});
        if (press_.tile.extension && endExtensionPreview) endExtensionPreview(press_.tile.extension->id, dragCenter());
    }
    press_ = {};
    resistance_ = {};
    resistance_.detachPadX = resistance_.detachPadY = 28.f;
    marked_ = false;
    cue_.snap(0.f);
    lift_.snap(0.f);
}

bool CustomizeSheet::overToolbar(Vec2 point) const {
    if (press_.fromToolbar)
        return (press_.tile.extension ? toolbar_.inset(-28, -28) : toolbar_.inset(-24, -26)).contains(point);
    return toolbar_.inset(-16, -24).contains(point);
}

void CustomizeSheet::layout(const ElementContext& c, Rect pane) {
    toolbar_ = {0, 0, c.vpW, Metrics::kToolbarHeight};
    const float top = std::max(pane.y, toolbar_.bottom());
    const float width = std::min(1360.0f, std::max(0.0f, pane.w - 12));
    card_ = {pane.x + (pane.w - width) * .5f, top, width, 0};
    extensions_ = extensions ? extensions() : std::vector<Extension>{};
    tiles_.clear();
    float x = 8, y = 4;
    const float avail = std::max(1.0f, width - 32);
    auto add = [&](Tile tile, float w) {
        if (x + w > avail - 8 && x > 8) {
            x = 8;
            y += 82;
        }
        tile.frame = {x, y, std::min(w, std::max(1.0f, avail - 16)), 66};
        x += w + 14;
        tiles_.push_back(std::move(tile));
    };
    for (auto item : firstItems) add({item, {}, {}}, itemWidth(item));
    for (const auto& extension : extensions_) add({{}, extension, {}}, 82);
    for (auto item : {Item::flexibleSpace, Item::fixedSpace}) add({item, {}, {}}, itemWidth(item));

    paletteContentHeight_ = std::max(144.0f, y + 70);
    const float availableHeight = std::max(0.0f, pane.bottom() - top - 20);
    card_.h = std::min(availableHeight, std::max(356.0f, 220 + paletteContentHeight_));
    const float paletteHeight = std::max(0.0f, std::min(paletteContentHeight_, card_.h - 220));
    palette_ = {card_.x + 16, card_.y + 48, avail, paletteHeight};
    paletteOffset_ = clampf(paletteOffset_, 0, std::max(0.0f, paletteContentHeight_ - palette_.h));
    for (auto& tile : tiles_) {
        tile.frame.x += palette_.x;
        tile.frame.y += palette_.y - paletteOffset_;
    }
    defaultStrip_ = {card_.x + 20, palette_.bottom() + 40, std::max(0.0f, card_.w - 40), 70};
    done_ = {card_.right() - 94, card_.bottom() - 44, 72, 28};
}

void CustomizeSheet::applyReset(BrowserToolbar& toolbar) {
    if (toolbar.customization) toolbar.customization->resetToDefaults();
    if (resetExtensions) resetExtensions();
    if (onChanged) onChanged();
}

bool CustomizeSheet::pressExtension(BrowserToolbar& toolbar) {
    if (!extensionAt) return false;
    auto id = extensionAt(pointer_);
    if (!id) return false;
    auto entry = std::find_if(extensions_.begin(), extensions_.end(),
        [&](const Extension& ext) { return ext.id == *id; });
    if (entry == extensions_.end()) return false;
    press_.target = Target::tile;
    press_.tile.extension = *entry;
    press_.fromToolbar = true;
    press_.offset = pointer_ - toolbar.extensions.cell(toolbar.extensions.hit(pointer_)).center();
    return true;
}

bool CustomizeSheet::beginCommandDrag(const InputEvent& event, BrowserToolbar& toolbar, float width) {
    if (isOpen() || !event.cmd || event.type != InputEvent::MouseDown ||
        toolbar.extensions.hit({event.x, event.y}) < 0 || !extensions) return false;
    clearPress();
    toolbar_ = {0, 0, width, Metrics::kToolbarHeight};
    pointer_ = press_.origin = {event.x, event.y};
    extensions_ = extensions();
    return pressExtension(toolbar);
}

bool CustomizeSheet::input(const InputEvent& event, BrowserToolbar& toolbar) {
    if (!open_ && !commandActive()) return false;
    using E = InputEvent;
    if (event.type == E::FocusLost || event.type == E::Cancel) {
        clearPress();
        return false;
    }
    if (event.type == E::KeyDown) {
        if (event.keyCode == KeyCode::Escape) {
            if (press_.target != Target::none) clearPress();
            else dismiss();
        }
        return true;
    }
    if (event.type == E::PointerLeave) return true;
    if (commandActive() && event.type != E::MouseMove && event.type != E::MouseUp) return true;
    pointer_ = {event.x, event.y};
    if (event.type == E::Scroll) {
        if (palette_.contains(pointer_)) {
            paletteOffset_ = clampf(paletteOffset_ - event.dy * (event.precise ? 1.0f : 32.0f),
                0, std::max(0.0f, paletteContentHeight_ - palette_.h));
        }
        return true;
    }

    if (event.type == E::MouseDown) {
        clearPress();
        press_.origin = pointer_;
        if (done_.contains(pointer_)) press_.target = Target::done;
        else if (defaultStrip_.contains(pointer_)) press_.target = Target::defaultSet;
        else if (palette_.contains(pointer_)) {
            for (const auto& tile : tiles_) {
                if (tile.frame.contains(pointer_)) {
                    press_.target = Target::tile;
                    press_.tile = tile;
                    break;
                }
            }
        } else if (toolbar_.contains(pointer_)) {
            if (pressExtension(toolbar)) return true;
            if (auto item = toolbar.customizableItemAt(pointer_)) {
                press_.target = Target::tile;
                press_.tile.native = item;
                press_.fromToolbar = true;
            }
        } else if (!card_.contains(pointer_)) {
            press_.target = Target::backdrop;
        }
        return true;
    }

    if (event.type == E::MouseMove) {
        if ((press_.target == Target::tile || press_.target == Target::defaultSet) &&
            (pointer_ - press_.origin).len() > (press_.tile.extension ? 4 : 5)) {
            if (!press_.dragging && press_.tile.extension)
                lift_.animateTo(1.f, {.14f, Animation::timingCurve(0, 0, .58f, 1)}, reduced_);
            press_.dragging = true;
        }
        if (press_.dragging) {
            if (press_.fromToolbar && press_.tile.extension) resistance_.update(toolbar_, pointer_);
            auto drop = overToolbar(pointer_) ? std::optional<Vec2>{pointer_} : std::nullopt;
            if (press_.tile.native && dragNative)
                dragNative(press_.fromToolbar || drop ? press_.tile.native : std::nullopt, drop);
            if (drop) press_.outsideSince.reset();
            else if (!press_.outsideSince) press_.outsideSince = dragTime();
            if (press_.tile.extension && previewExtensionDrop) previewExtensionDrop(press_.tile.extension->id, drop);
        }
        return true;
    }

    if (event.type == E::MouseUp) {
        const auto pressed = press_;
        if (commandActive() && !pressed.dragging) {
            const int slot = toolbar.extensions.hit(pointer_);
            clearPress();
            if (slot >= 0 && extensionAt && extensionAt(pointer_) == pressed.tile.extension->id && toolbar.onAction)
                toolbar.onAction(BrowserToolbar::Action::Extension, slot);
            return true;
        }
        if (pressed.target == Target::done && done_.contains(pointer_)) dismiss();
        else if (pressed.target == Target::backdrop && !card_.contains(pointer_) && !toolbar_.contains(pointer_)) dismiss();
        else if (pressed.target == Target::defaultSet &&
                 ((!pressed.dragging && defaultStrip_.contains(pointer_)) || (pressed.dragging && overToolbar(pointer_)))) {
            applyReset(toolbar);
        } else if (pressed.target == Target::tile) {
            const bool drop = pressed.dragging && overToolbar(pointer_);
            const bool removal = pressed.dragging && pressed.fromToolbar && !drop &&
                (!pressed.tile.extension || (pressed.outsideSince && dragTime() - *pressed.outsideSince >= removalDelay));
            const bool toggle = !pressed.dragging && !pressed.fromToolbar &&
                                palette_.contains(pointer_) && pressed.tile.frame.contains(pointer_);
            if (pressed.tile.native && toolbar.customization) {
                auto item = *pressed.tile.native;
                if (isSpacer(item) && pressed.fromToolbar && pressed.dragging)
                    toolbar.moveSpacer(pressed.origin, drop ? std::optional<Vec2>(pointer_) : std::nullopt);
                else if (drop) toolbar.placeCustomItem(item, pointer_);
                else if (removal) toolbar.customization->setVisible(false, item);
                else if (toggle) toolbar.customization->toggle(item);
                if ((drop || removal || toggle) && onChanged) onChanged();
            } else if (pressed.tile.extension) {
                const auto& ext = *pressed.tile.extension;
                if (drop && placeExtension) placeExtension(ext.id, pointer_);
                else if (drop && setExtensionVisible) setExtensionVisible(ext.id, true);
                else if (removal && setExtensionVisible) {
                    if (!reduced_) {
                        removed_ = pressed.tile;
                        auto center = dragCenter();
                        removed_.frame = {center.x - 18, center.y - 18, 36, 36};
                        removal_.snap(0.f);
                        removal_.animateTo(1.f, {.16f, Animation::timingCurve(.42f, 0, 1, 1)});
                    }
                    setExtensionVisible(ext.id, false);
                }
                else if (toggle && setExtensionVisible) setExtensionVisible(ext.id, !ext.visible);
                if ((drop || removal || toggle) && onChanged) onChanged();
            }
        }
        clearPress();
        return true;
    }
    return true;
}

void CustomizeSheet::drawTile(const ElementContext& c, DrawList& out, Renderer& renderer,
                              const Tile& tile, bool visible, Vec4 clip, bool label, bool compact) const {
    const Rect r = tile.frame;
    const bool spacer = tile.native && isSpacer(*tile.native);
    const float alpha = visible && !spacer ? .34f : 1.0f;
    const float centerY = r.y + 18;
    const float font = compact ? 16 : 21;
    auto color = ink(c.darkMode, alpha * .94f);
    auto pill = [&](float w, float h) {
        w = std::min(w, r.w - 2);
        Rect b{r.center().x - w / 2, centerY - h / 2, w, h};
        out.uiOverlayRects.push_back(makeRectCmd(c, b, h / 2,
            ink(c.darkMode, alpha * (c.darkMode ? .08f : .055f)),
            ink(c.darkMode, alpha * (c.darkMode ? .14f : .09f)), .5f, {}, 0, 0, clip));
        return b;
    };

    if (tile.native == Item::backForward) {
        auto b = pill(compact ? 50 : 62, 28);
        putTextCmd(c, out, "sf:chevron.left", b.center().x - b.w / 4, centerY, 13, FontWeight::Medium, color, 1, 2, clip);
        putTextCmd(c, out, "sf:chevron.right", b.center().x + b.w / 4, centerY, 13, FontWeight::Medium, color, 1, 2, clip);
    } else if (tile.native == Item::addressBar) {
        auto b = pill(234, 28);
        putTextCmd(c, out, "sf:magnifyingglass", b.x + 13, centerY, 11, FontWeight::Medium, color, 1, 2, clip);
        Vec4 textClip{std::max(clip.x, b.x + 24), std::max(clip.y, b.y),
            std::max(0.0f, std::min(clip.x + clip.z, b.right() - 7) - std::max(clip.x, b.x + 24)),
            std::max(0.0f, std::min(clip.y + clip.w, b.bottom()) - std::max(clip.y, b.y))};
        if (textClip.z > 0 && textClip.w > 0)
            putTextCmd(c, out, "Search or enter website name", b.x + 25, centerY,
                11, FontWeight::Regular, ink(c.darkMode, alpha * .58f), 0, 2, textClip);
    } else if (spacer) {
        const float w = std::min(r.w - 2, tile.native == Item::flexibleSpace ? 62.f : 30.f);
        Rect b{r.center().x - w / 2, centerY - 11, w, 22};
        dashedBox(c, out, b, ink(c.darkMode, .28f), clip);
        putTextCmd(c, out, tile.native == Item::flexibleSpace ? "←  →" : "↔",
            b.center().x, b.center().y, 11, FontWeight::Medium, ink(c.darkMode, .68f), 1, 2, clip);
    } else if (tile.extension && tile.extension->icon) {
        float size = compact ? 18 : 22;
        ImageStyle style;
        style.layer = ImageLayer::Overlay;
        style.radius = 4.5f;
        style.opacity = alpha;
        style.clipRect = clip;
        out.drawImage(tile.extension->icon, {r.center().x - size / 2, centerY - size / 2, size, size}, style);
    } else {
        std::string symbol = tile.native ? toolbarItemSymbol(*tile.native) : "puzzlepiece.extension.fill";
        putTextCmd(c, out, "sf:" + symbol, r.center().x, centerY, font, FontWeight::Regular, color, 1, 2, clip);
    }
    if (!label) return;
    std::string title = tile.native ? toolbarItemLabel(*tile.native) : tile.extension->name;
    const float size = compact ? 9.5f : 10.5f;
    const auto weight = FontWeight::Regular;
    const Vec4 titleColor = ink(c.darkMode, alpha * .86f);
    Vec4 titleClip{std::max(clip.x, r.x + 1), std::max(clip.y, r.y + 36),
        std::max(0.0f, std::min(clip.x + clip.z, r.right() - 1) - std::max(clip.x, r.x + 1)),
        std::max(0.0f, std::min(clip.y + clip.w, r.bottom()) - std::max(clip.y, r.y + 36))};
    if (titleClip.z <= 0 || titleClip.w <= 0) return;
    auto split = title.find(' ');
    if (!compact && split != std::string::npos && renderer.measureTextWidth(title, size, weight) > r.w - 2) {
        putTextCmd(c, out, title.substr(0, split), r.center().x, r.y + 45, size, weight, titleColor, 1, 2, titleClip);
        putTextCmd(c, out, title.substr(split + 1), r.center().x, r.y + 57, size, weight, titleColor, 1, 2, titleClip);
    } else {
        putTextCmd(c, out, title, r.center().x, r.y + 45, size, weight, titleColor, 1, 2, titleClip);
    }
}

void CustomizeSheet::drawDefault(const ElementContext& c, DrawList& out, Renderer& renderer, Rect r) const {
    out.uiOverlayRects.push_back(makeRectCmd(c, r, 14, ink(c.darkMode, .02f), ink(c.darkMode, .12f), 1));
    std::vector<Tile> items = {{Item::sidebar, {}, {}}, {Item::backForward, {}, {}}, {Item::flexibleSpace, {}, {}}};
    for (size_t i = 0; i < std::min<size_t>(3, extensions_.size()); ++i) items.push_back({{}, extensions_[i], {}});
    for (auto item : {Item::addressBar, Item::flexibleSpace, Item::downloads, Item::share, Item::newTab, Item::tabOverview})
        items.push_back({item, {}, {}});
    const float addressWidth = std::min(234.0f, r.w * .24f);
    const float cellWidth = std::max(24.0f, (r.w - 24 - addressWidth) / (items.size() - 1));
    float x = r.x + 12;
    for (auto& tile : items) {
        float w = tile.native == Item::addressBar ? addressWidth : cellWidth;
        tile.frame = {x, r.y + 5, w, r.h - 10};
        drawTile(c, out, renderer, tile, false, clipOf(r), true, true);
        x += w;
    }
}

void CustomizeSheet::draw(const ElementContext& c, DrawList& out, Renderer& renderer,
                          BrowserToolbar& toolbar, Rect pane) {
    if (!isOpen()) return;
    layout(c, pane);
    if (card_.w <= 0 || card_.h <= 0) return;

    // A pivot 12 / .025 points above the top combines the Swift sheet's
    // 12-point slide and top-centered scale in a single transform.
    const float progress = reveal_.value();
    const float scale = lerpf(.975f, 1.f, progress);
    const PopoverTransform xf{{card_.center().x, card_.y - 12.f / .025f}, scale, progress};
    Rect clip = card_;
    clip.y += 12.f * (1.f - progress) / scale;
    const ScopedPopoverTransform transition(out, xf, reveal_.running() ? clip : Rect{});

    // Square joining edge at the toolbar and continuous lower sheet corners.
    Rect glassBox = {card_.x, card_.y - 22, card_.w, card_.h + 22};
    auto glass = makeGlassCmd(c, glassBox, 22, GlassVariant::Menu, {}, clipOf(card_));
    glass.menuSurface = 1u;
    glass.fillColor = c.darkMode ? Vec4::rgba(.11f, .12f, .15f, .16f) : Vec4::rgba(1.0f, 1.0f, 1.0f, .15f);
    glass.shadowAlpha *= .6f;
    glass.shadowBlur = 28;
    glass.shadowOffsetY = 10;
    out.glassOverlay.push_back(glass);
    out.uiOverlayRects.push_back(makeRectCmd(c, glassBox, 22, {}, ink(c.darkMode, .11f), .75f, {}, 0, 0, clipOf(card_)));
    putTextCmd(c, out, "Drag your favorite items into the toolbar…", card_.x + 24, card_.y + 24,
        13, FontWeight::Semibold, ink(c.darkMode, .92f), 0, 2, clipOf(card_));

    for (const auto& tile : tiles_) {
        if (tile.frame.bottom() <= palette_.y || tile.frame.y >= palette_.bottom()) continue;
        bool visible = tile.native
            ? toolbar.customization && toolbar.customization->isVisibleInToolbar(*tile.native)
            : tile.extension->visible;
        if (press_.dragging && !press_.fromToolbar && press_.target == Target::tile &&
            tile.native == press_.tile.native && (tile.native || tile.extension->id == press_.tile.extension->id))
            continue;
        drawTile(c, out, renderer, tile, visible, clipOf(palette_));
    }
    if (paletteContentHeight_ > palette_.h && palette_.h > 1) {
        float thumbHeight = std::max(20.0f, palette_.h * palette_.h / paletteContentHeight_);
        float thumbY = palette_.y + (palette_.h - thumbHeight) * paletteOffset_ / (paletteContentHeight_ - palette_.h);
        out.uiOverlayRects.push_back(makeRectCmd(c, {palette_.right() - 3, thumbY, 3, thumbHeight}, 1.5f, ink(c.darkMode, .25f)));
    }
    putTextCmd(c, out, "… or drag the default set into the toolbar.", card_.x + 24, palette_.bottom() + 16,
        13, FontWeight::Semibold, ink(c.darkMode, .92f), 0, 2, clipOf(card_));
    drawDefault(c, out, renderer, defaultStrip_);
    const Vec4 doneFill = press_.target == Target::done && done_.contains(pointer_) ? Vec4::hex(0x0069D5) : Vec4::hex(0x0A84FF);
    out.uiOverlayRects.push_back(makeRectCmd(c, done_, 14, doneFill));
    putTextCmd(c, out, "Done", done_.center().x, done_.center().y, 13, FontWeight::Semibold, Vec4::hex(0xFFFFFF), 1, 2);

}

void CustomizeSheet::drawDrag(const ElementContext& c, DrawList& out, Renderer& renderer) const {
    if (!animatingDrag()) return;
    const DrawList::ScopedOverlayGroup layer(out, DrawList::OverlayLayer::Popover);
    if (removal_.running()) {
        const float progress = removal_.value();
        const ScopedPopoverTransform poof(out, {removed_.frame.center(), lerpf(.90f, .25f, progress), .62f * (1 - progress)});
        drawTile(c, out, renderer, removed_, false, clipOf({0, 0, c.vpW, c.vpH}), false, true);
    }
    if (!press_.dragging) return;
    if (press_.target == Target::defaultSet) {
        const float w = std::min(680.0f, defaultStrip_.w);
        drawDefault(c, out, renderer, {pointer_.x - w / 2, pointer_.y - 31, w, 62});
        return;
    }
    Tile ghost = press_.tile;
    const Vec4 clip = clipOf({0, 0, c.vpW, c.vpH});
    if (!press_.fromToolbar || (ghost.native && isSpacer(*ghost.native))) {
        const float w = ghost.native ? itemWidth(*ghost.native) : 82;
        ghost.frame = {pointer_.x - w / 2, pointer_.y - 18, w, 36};
        drawTile(c, out, renderer, ghost, false, clip, false);
        return;
    }
    if (ghost.extension) {
        auto pos = dragCenter();
        pos.y = clampf(pos.y, 20, c.vpH - 20);
        ghost.frame = {pos.x - 18, pos.y - 18, 36, 36};
        {
            const float scale = lerpf(1.f + .12f * lift_.value(), .90f, cue_.value());
            const ScopedPopoverTransform lift(out, {pos, scale, 1.f - .38f * cue_.value()});
            drawTile(c, out, renderer, ghost, false, clip, false, true);
        }
        if (marked_) {
            out.uiOverlayRects.push_back(makeRectCmd(c, {pos.x + 3, pos.y - 16, 14, 14}, 7, Vec4::hex(0x666666)));
            putTextCmd(c, out, "×", pos.x + 10, pos.y - 9, 12, FontWeight::Medium, Vec4::hex(0xffffff), 1, 2);
        }
        return;
    }
    const float alpha = overToolbar(pointer_) ? .95f : .55f;
    if (ghost.native == Item::addressBar) {
        out.uiOverlayRects.push_back(makeRectCmd(c, {pointer_.x - 110, pointer_.y - 16, 220, 32}, 16,
            ink(c.darkMode, alpha * (c.darkMode ? .18f : .10f))));
        putTextCmd(c, out, toolbarItemLabel(*ghost.native), pointer_.x, pointer_.y, 11.5f,
            FontWeight::Medium, ink(c.darkMode, alpha), 1, 2);
    } else {
        putTextCmd(c, out, "sf:" + toolbarItemSymbol(*ghost.native), pointer_.x, pointer_.y, 18,
            FontWeight::Medium, ink(c.darkMode, alpha), 1, 2);
    }
}

} // namespace safarium
