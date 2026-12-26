#include "customize_sheet.hpp"
#include "scroll_units.hpp"
#include "glass_button_style.hpp"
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
    Item::backForward, Item::share, Item::newTab, Item::sidebar, Item::tabOverview,
    Item::startPage, Item::home, Item::history, Item::bookmarks, Item::zoom, Item::downloads
};
constexpr Item secondItems[] = {
    Item::settings, Item::reload, Item::print, Item::webInspector, Item::privacyReport, Item::addressBar
};
constexpr float rowPitch = 70.f;
constexpr float addressWidth = 338.f;

float itemWidth(Item item) {
    return item == Item::addressBar ? addressWidth : 88.f;
}

Vec4 clipOf(Rect rect) {
    return {rect.x, rect.y, rect.w, rect.h};
}

Vec4 ink(bool dark, float alpha = 1) {
    return Vec4::hex(dark ? 0xFFFFFF : 0x242424, alpha);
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
    const float width = std::clamp(pane.w - 24.f, 0.f, 1432.f);
    card_ = {pane.x + (pane.w - width) * .5f, top, width, 0};
    extensions_ = extensions ? extensions() : std::vector<Extension>{};
    tiles_.clear();
    const float inset = std::min(24.f, width * .08f);
    const float avail = std::max(1.f, width - 2 * inset);
    const int capacity = std::max(1, int(avail / 92.f));
    int columns = std::min(capacity, int(std::size(firstItems)));
    int row = 0, col = 0;
    auto add = [&](Tile tile) {
        const int span = tile.native == Item::addressBar ? std::min(4, columns) : 1;
        if (col + span > columns) { ++row; col = 0; }
        const float pitch = avail / columns;
        tile.frame = {col * pitch, row * rowPitch, span * pitch, rowPitch - 4};
        col += span;
        tiles_.push_back(std::move(tile));
    };
    for (auto item : firstItems) add({item, {}, {}});
    // On wide windows keep related groups together. Narrow windows reflow.
    if (col == columns) {
        ++row;
        col = 0;
        columns = std::min(capacity, int(std::size(secondItems) + 3 + extensions_.size() + 2));
    }
    for (auto item : secondItems) add({item, {}, {}});
    for (const auto& extension : extensions_) add({{}, extension, {}});
    for (auto item : {Item::flexibleSpace, Item::fixedSpace}) add({item, {}, {}});

    paletteContentHeight_ = (row + 1) * rowPitch;
    const float availableHeight = std::max(0.f, pane.bottom() - top - 12);
    card_.h = std::min(availableHeight, 236.f + paletteContentHeight_);
    const float tighten = std::clamp(236.f + paletteContentHeight_ - card_.h, 0.f, 50.f);
    palette_ = {card_.x + inset, top + 45.f - tighten * .16f, avail,
                std::max(0.f, card_.h - 236.f + tighten)};
    paletteOffset_ = clampf(paletteOffset_, 0.f, std::max(0.f, paletteContentHeight_ - palette_.h));
    for (auto& tile : tiles_) {
        tile.frame.x += palette_.x;
        tile.frame.y += palette_.y - paletteOffset_;
    }
    defaultStrip_ = {palette_.x, card_.bottom() - 138.f + tighten * .28f, avail, 70.f};
    done_ = {defaultStrip_.right() - 64.f, card_.bottom() - 39.f + tighten * .1f, 64.f, 22.f};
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
    glassPress_.input(event);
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
            paletteOffset_ = clampf(paletteOffset_ - event.dy * (scrollUsesPoints(event) ? 1.0f : 32.0f),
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
    const float alpha = visible && !spacer ? .41f : 1.f;
    const float cx = r.center().x, cy = r.y + 18;
    const auto color = ink(c.darkMode, alpha * .96f);
    auto pill = [&](float w, float h = 33.f) {
        w = std::min(w, r.w - 2);
        Rect b{cx - w / 2, cy - h / 2, w, h};
        const auto face = c.darkMode ? Vec4::hex(0x121213, .84f * alpha) : Vec4::hex(0xffffff, .90f * alpha);
        out.uiOverlayRects.push_back(makeRectCmd(c, b, h / 2, face, ink(c.darkMode, .055f * alpha), .5f,
                                                 {}, 0, 0, clip));
        return b;
    };
    auto glyph = [&](const std::string& symbol, float x, float size) {
        putTextCmd(c, out, symbol, x, cy, size, FontWeight::Regular, color, 1, 2, clip);
    };
    if (tile.native == Item::backForward || tile.native == Item::zoom) {
        const auto b = pill(66);
        out.uiOverlayRects.push_back(makeRectCmd(c, {cx, cy-9, 1, 18}, 0, ink(c.darkMode, .32f*alpha), {}, 0, {}, 0, 0, clip));
        const bool zoom = tile.native == Item::zoom;
        glyph(zoom ? "A" : "sf:chevron.left", cx - b.w / 4, zoom ? 11 : 14);
        glyph(zoom ? "A" : "sf:chevron.right", cx + b.w / 4, 14);
    } else if (tile.native == Item::addressBar) {
        const auto b = pill(addressWidth, compact ? 33 : 29);
        const bool split = b.w >= 260;
        const float leading = split ? 30.f : 14.f;
        glyph("sf:globe", b.x + leading, 11);
        const auto text = renderer.fitText("Search or enter website name", b.w - leading - (split ? 98 : 22),
                                           12, FontWeight::Regular);
        putTextCmd(c, out, text, b.x + leading + 9, cy, 12, FontWeight::Regular, color, 0, 2, clip);
        if (split) {
            glyph("sf:apple.logo", b.right() - 75, 11);
            glyph("Apple", b.right() - 45, 12);
        }
    } else if (spacer) {
        const Rect b{cx - 14, cy - 13, 28, 26};
        out.uiOverlayRects.push_back(makeRectCmd(c, b, 0, {}, ink(c.darkMode,.24f), 1, {}, 0, 0, clip));
        if (tile.native == Item::flexibleSpace)
            putTextCmd(c, out, "sf:arrow.left.and.right", cx, cy, 14, FontWeight::Regular,
                       ink(c.darkMode, .55f), 1, 2, clip);
    } else {
        pill(34);
        if (tile.extension && tile.extension->icon) {
            ImageStyle style;
            style.layer = ImageLayer::Overlay;
            style.radius = 4;
            style.opacity = alpha;
            style.clipRect = clip;
            out.drawImage(tile.extension->icon, {cx - 9, cy - 9, 18, 18}, style);
        } else {
            std::string symbol = tile.native ? toolbarItemSymbol(*tile.native) : "puzzlepiece.extension.fill";
            if (tile.native == Item::history) symbol = "clock";
            if (tile.native == Item::bookmarks) symbol = "star";
            if (tile.native == Item::webInspector) symbol = "info.circle";
            if (tile.native == Item::startPage) symbol = "circle.grid.3x3.fill";
            glyph("sf:" + symbol, cx, 16);
        }
    }
    if (!label) return;
    const std::string title = tile.native == Item::addressBar ? "Address, Search, and Tabs"
        : tile.native ? toolbarItemLabel(*tile.native) : tile.extension->name;
    const auto weight = FontWeight::Regular;
    constexpr float size = 10.5f;
    auto line = [&](const std::string& text, float y) {
        putTextCmd(c, out, renderer.fitText(text, r.w - 4, size, weight), cx, y, size, weight,
                   ink(c.darkMode, alpha * .68f), 1, 2, clip);
    };
    const auto split = title.rfind(' ');
    if (!compact && split != std::string::npos && renderer.measureTextWidth(title, size, weight) > std::min(86.f, r.w - 4) &&
        tile.native != Item::addressBar) {
        line(title.substr(0, split), r.y + 44);
        line(title.substr(split + 1), r.y + 57);
    } else line(title, r.y + 44);
}

void CustomizeSheet::drawDefault(const ElementContext& c, DrawList& out, Renderer& renderer, Rect r) const {
    out.uiOverlayRects.push_back(makeRectCmd(c, r, 10, ink(c.darkMode, c.darkMode ? .042f : .05f)));
    std::vector<Tile> items = {{Item::sidebar, {}, {}}, {Item::backForward, {}, {}}, {Item::privacyReport, {}, {}}};
    for (const auto& extension : extensions_) items.push_back({{}, extension, {}});
    for (auto item : {Item::addressBar, Item::downloads, Item::share, Item::newTab, Item::tabOverview})
        items.push_back({item, {}, {}});
    const float addr = std::min(addressWidth, r.w * .28f);
    const float available = r.w - addr - 20;
    const int slots = std::max(1, int(available / 77));
    const bool overflow = int(items.size()) - 1 > slots;
    const float cell = available / std::min(slots, int(items.size()) - 1);
    float x = r.x + 10;
    int remaining = slots - (overflow ? 1 : 0);
    const Vec4 clip = clipOf(r);
    for (auto& tile : items) {
        const bool address = tile.native == Item::addressBar;
        if (!address && remaining <= 0) continue;
        // Keep the address field and primary controls visible when there are many extensions.
        if (tile.extension && remaining <= 4) continue;
        if (!address) --remaining;
        const float w = address ? addr : cell;
        tile.frame = {x, r.y + (r.h - 54) * .5f, w, 54};
        drawTile(c, out, renderer, tile, false, clip, true, true);
        x += w;
    }
    if (overflow) {
        const Vec2 center{r.right() - 34, r.center().y - 9};
        out.uiOverlayRects.push_back(makeRectCmd(c, {center.x-16, center.y-16, 32, 32}, 16,
            Vec4::hex(c.darkMode ? 0x171718 : 0xffffff, .85f)));
        putTextCmd(c, out, "sf:chevron.right.2", center.x, center.y, 14, FontWeight::Regular, ink(c.darkMode), 1, 2, clip);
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

    const DrawList::ScopedOverlayGroup panel(out, DrawList::OverlayLayer::Panel);
    auto glass = makeGlassCmd(c, card_, 22, GlassVariant::Menu);
    glass.menuSurface = 1u;
    glass.blurMix = 1.f;
    glass.refractionAmount = 0.f;
    glass.rimHighlightAmount = .08f;
    glass.faceBlack = c.darkMode ? .08f : .56f;
    glass.faceWhite = c.darkMode ? .70f : 1.f;
    glass.saturation = 1.1f;
    glass.fillColor = c.darkMode ? Vec4::hex(0x232325, .34f) : Vec4::hex(0xf6f6f8, .45f);
    glass.shadowAlpha = .24f;
    glass.shadowBlur = 28;
    glass.shadowOffsetY = 10;
    out.glassOverlay.push_back(glass);
    out.uiOverlayRects.push_back(makeRectCmd(c, card_, 22, {}, ink(c.darkMode, .10f), .75f));
    putTextCmd(c, out, "Drag your favorite items into the toolbar…", palette_.x, card_.y + 22,
        12, FontWeight::Regular, ink(c.darkMode, .92f), 0, 2, clipOf(card_));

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
    putTextCmd(c, out, "… or drag the default set into the toolbar.", palette_.x, defaultStrip_.y - 20,
        12, FontWeight::Regular, ink(c.darkMode, .92f), 0, 2, clipOf(card_));
    drawDefault(c, out, renderer, defaultStrip_);
    const float divider = std::round((defaultStrip_.bottom() + done_.y) / 2);
    out.uiOverlayRects.push_back(makeRectCmd(c, {palette_.x, divider, palette_.w, 1}, 0, ink(c.darkMode, .08f)));
    const auto state = glassPress_.button(c, done_, press_.target == Target::done);
    out.uiOverlayRects.push_back(makeRectCmd(c, done_, 5,
        Vec4::hex(state.pressed ? 0x1551c7 : state.hovered ? 0x387bff : 0x306cf4)));
    putTextCmd(c, out, "Done", done_.center().x, done_.center().y, 12, FontWeight::Regular,
               Vec4::hex(0xffffff), 1, 2);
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
