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

// The floating control crosses both the sheet and raw page content. Bound
// the transmitted luminance even when the page under a dark toolbar is white.
void styleFloatingGlass(const ElementContext& c, DrawList& out, size_t first) {
    if (!c.darkMode) return;
    for (size_t i = first; i < out.glassOverlay.size(); ++i) {
        auto& face = out.glassOverlay[i];
        face.darkMode = 1;
        face.fillColor = Vec4::hex(0x28282c, .56f * c.optFillAlpha);
        face.faceBlack = .085f;
        face.faceWhite = .64f;
        face.maxLuma = .30f;
        face.rimHighlightAmount = .29f * c.optRim;
        face.bleedAmount = .18f;
        face.toolbarSurface = 2;
    }
}

} // namespace

void CustomizeSheet::open(bool reduced) {
    surface_ = {};
    clearPress();
    tileSlots_.clear();
    lastLayoutWidth_ = 0;
    targetPaletteHeight_ = 0;
    hasPaletteHeight_ = false;
    paletteOffset_ = 0;
    open_ = true;
    reduced_ = reduced;
    reveal_.animateTo(1.f, {.36f, Animation::timingCurve(.22f, 1, .36f, 1)}, reduced_);
}

void CustomizeSheet::dismiss(bool immediate) {
    surface_.cancel();
    if (immediate) { clearPress(); releases_.clear(); }
    else cancelDrag();
    open_ = false;
    reveal_.animateTo(0.f, {.24f, Animation::timingCurve(.40f, 0, 1, 1)}, immediate || reduced_);
}

void CustomizeSheet::tick(float dt, bool reduced) {
    reduced_ = reduced;
    if (reduced) {
        reveal_.snap(open_ ? 1.f : 0.f);
        if (hasPaletteHeight_) paletteHeight_.snap(targetPaletteHeight_);
    } else {
        reveal_.tick(dt);
        paletteHeight_.tick(dt);
    }
    for (auto& slot : tileSlots_) slot.motion.tick(dt, reduced);
    if (press_.dragging) {
        if (commandActive()) resistance_.tick(reduced ? 1.f : dt);
        const bool marked = removalCue();
        if (marked != marked_) {
            marked_ = marked;
            cue_.animateTo(marked ? 1.f : 0.f, {.14f, Animation::timingCurve(0, 0, .58f, 1)}, reduced);
        }
        lift_.tick(dt);
        cue_.tick(dt);
        if (reduced) caption_.snap(captionHidden_ ? 0.f : 1.f);
        else caption_.tick(dt);
    }
    std::erase_if(releases_, [&](Release& release) {
        release.progress.tick(dt);
        return reduced || !release.progress.running();
    });
}

bool CustomizeSheet::Tile::matches(const Tile& other) const {
    if (native) return native == other.native;
    return extension && other.extension && extension->id == other.extension->id;
}

bool CustomizeSheet::Press::matches(const Tile& other) const {
    return target == Target::tile && tile.matches(other);
}

Vec2 CustomizeSheet::dragCenter() const {
    if (!commandActive()) {
        auto center = pointer_ - press_.offset;
        // Keep the icon on screen even when the label is the grab point.
        if (press_.target == Target::tile) center.y = std::max(20.f, center.y);
        return center;
    }
    const auto start = press_.origin - press_.offset;
    const Rect home{start.x - 18, start.y - 18, 36, 36};
    auto center = resistance_.frame(home, toolbar_, press_.origin, pointer_).center();
    center.x = clampf(center.x, 20, toolbar_.w - 20);
    return center;
}

CustomizeSheet::Visual CustomizeSheet::draggingVisual() const {
    const auto& start = press_.pickup;
    const float t = reduced_ ? 1.f : lift_.progress();
    const float cue = lerpf(start.cue, cue_.value(), t);
    const float scale = reduced_ ? 1.f : lift_.scale() + (start.scale - 1.f) * (1 - t);
    return {start.center + (dragCenter() - start.center) * t,
            lerpf(scale, .90f, reduced_ ? 0.f : cue * t),
            lerpf(start.lift, 1.f, t), cue, lerpf(start.alpha, 1.f, t), caption_.value()};
}

CustomizeSheet::Visual CustomizeSheet::Release::visual() const {
    const float t = progress.value();
    if (landing == Landing::remove)
        return {start.center, lerpf(start.scale, .25f, t), start.lift, start.cue, start.alpha * (1 - t), start.caption};
    // Hand the icon back to its destination only after it reaches the cell.
    constexpr float arrival = .88f;
    const float u = clampf(t, 0.f, 1.f);
    const float settle = landing == Landing::toolbar
        ? clampf((t - arrival) / (1 - arrival), 0.f, 1.f) : u * u * u;
    const float travel = landing == Landing::toolbar ? std::min(1.f, t / arrival) : t;
    if (drag.target == Target::defaultSet && landing == Landing::toolbar)
        return {start.center + (target - start.center) * t, 1, start.lift, 0, start.alpha * (1 - t)};
    return {start.center + (target - start.center) * travel, lerpf(start.scale, 1.f, t),
            start.lift * (1 - settle), start.cue * (1 - t),
            landing == Landing::toolbar ? start.alpha * (1 - settle) : lerpf(start.alpha, 1, t),
            lerpf(start.caption, landing == Landing::toolbar ? 0.f : 1.f, t)};
}

void CustomizeSheet::prepareToolbar(BrowserToolbar& toolbar, const std::vector<std::string>& ids) {
    for (auto& release : releases_) {
        if (release.landing != Landing::toolbar || release.drag.target != Target::tile) continue;
        const auto& tile = release.drag.tile;
        const float opacity = 1 - release.visual().alpha;
        Rect destination{};
        if (tile.native) {
            destination = toolbar.landCustomizationButton(*tile.native, opacity);
        } else {
            const auto it = std::find(ids.begin(), ids.end(), tile.extension->id);
            if (it == ids.end()) continue;
            const int slot = int(it - ids.begin());
            destination = toolbar.extensions.cell(slot);
            if (destination.w > 0) {
                auto& button = toolbar.extensions.buttons[slot];
                button.landingOpacity = opacity;
                button.movement = {};
            }
        }
        if (destination.w > 0) release.target = destination.center();
    }
}

void CustomizeSheet::finishDrag(Landing landing) {
    if (!press_.dragging || reduced_) return;
    auto home = press_.origin - press_.offset;
    if (landing == Landing::toolbar) home = {dragCenter().x, toolbar_.center().y};
    else if (landing == Landing::palette && press_.target == Target::tile) {
        for (const auto& tile : tiles_) {
            if (!press_.matches(tile)) continue;
            home = {tile.frame.center().x, tile.frame.y + 18.f};
            break;
        }
    }
    Release release{press_, draggingVisual(), landing, home};
    if (landing == Landing::remove)
        release.progress.animateTo(1.f, {.16f, Animation::timingCurve(.42f, 0, 1, 1)});
    else release.progress.animateTo(1.f, {.25f, Animation::spring(1.13f, 1.f)});
    releases_.push_back(std::move(release));
}

void CustomizeSheet::cancelDrag() {
    finishDrag(press_.fromToolbar ? Landing::toolbar : Landing::palette);
    clearPress();
}

void CustomizeSheet::clearPress() {
    if (press_.dragging) {
        if (press_.tile.native && dragNative) dragNative({}, {});
        if (press_.tile.extension && endExtensionPreview) endExtensionPreview();
    }
    press_ = {};
    resistance_ = {};
    resistance_.detachPadX = resistance_.detachPadY = 28.f;
    marked_ = false;
    cue_.snap(0.f);
    lift_.reset();
}

bool CustomizeSheet::overToolbar(Vec2 point) const {
    // The sheet starts immediately below the toolbar. Never treat its first
    // rows as insertion targets. Command-drag retains its breakaway margin.
    return (commandActive() ? toolbar_.inset(-28, -28) : toolbar_).contains(point);
}

bool CustomizeSheet::removing() const {
    if (!press_.fromToolbar || overToolbar(pointer_)) return false;
    if (commandActive()) return press_.outsideSince && dragTime() - *press_.outsideSince >= removalDelay;
    return card_.contains(pointer_);
}

bool CustomizeSheet::removalCue() const {
    return removing() && (commandActive() || (press_.tile.native && isSpacer(*press_.tile.native)));
}

bool CustomizeSheet::inPalette(const Tile& tile, const BrowserToolbar& toolbar) const {
    if (tile.native && isSpacer(*tile.native)) return true;
    if (press_.dragging && press_.matches(tile)) {
        if (!press_.fromToolbar) return !overToolbar(pointer_);
        return !commandActive() && card_.contains(pointer_) && !overToolbar(pointer_);
    }
    for (const auto& release : releases_) {
        if (release.drag.matches(tile)) return release.landing == Landing::palette;
    }
    return !tile.inToolbar(toolbar);
}

Vec2 CustomizeSheet::tileOffset(const Tile& tile) const {
    for (const auto& slot : tileSlots_) {
        if (slot.tile.matches(tile)) return slot.motion.offset();
    }
    return {};
}

void CustomizeSheet::layout(const ElementContext& c, const BrowserToolbar& toolbar, Rect pane) {
    toolbar_ = {0, 0, c.vpW, Metrics::kToolbarHeight};
    const float top = std::max(pane.y, toolbar_.bottom());
    const float width = std::clamp(pane.w - 24.f, 0.f, 1432.f);
    Rect nextCard{pane.x + (pane.w - width) * .5f, top, width, 0};
    extensions_ = extensions ? extensions() : std::vector<Extension>{};
    const auto previousSlots = std::move(tileSlots_);
    tileSlots_.clear();
    tiles_.clear();
    const float inset = std::min(24.f, width * .08f);
    const float avail = std::max(1.f, width - 2 * inset);
    const int capacity = std::max(1, int(avail / 92.f));
    const int columns = std::min(capacity, int(std::size(firstItems)));
    const bool animateReflow = !reduced_ && std::abs(width - lastLayoutWidth_) < 1.f && !previousSlots.empty();
    int row = 0, col = 0;
    std::optional<float> revealLocalY;
    auto add = [&](Tile tile) {
        if (!inPalette(tile, toolbar)) return;
        const int span = tile.native == Item::addressBar ? std::min(4, columns) : 1;
        if (col + span > columns) { ++row; col = 0; }
        const float pitch = avail / columns;
        tile.frame = {col * pitch, row * rowPitch, span * pitch, rowPitch - 4};
        col += span;
        const Vec2 localCenter{tile.frame.center().x, tile.frame.y + 18.f};
        TileSlot slot{tile, localCenter, {}};
        if (animateReflow) {
            for (const auto& prev : previousSlots) {
                if (!prev.tile.matches(tile)) continue;
                if ((localCenter - prev.localCenter).len() > .5f) {
                    const Vec2 oldVisual = prev.localCenter + prev.motion.offset();
                    if ((oldVisual - localCenter).len() > .5f)
                        slot.motion.start(oldVisual - localCenter);
                } else {
                    slot.motion = prev.motion;
                }
                break;
            }
        }
        const bool returningFromToolbar = (press_.dragging && press_.fromToolbar && press_.matches(tile)) ||
            std::any_of(releases_.begin(), releases_.end(), [&](const Release& r) {
                return r.landing == Landing::palette && r.drag.fromToolbar && r.drag.matches(tile);
            });
        if (returningFromToolbar) revealLocalY = tile.frame.y;
        tileSlots_.push_back(std::move(slot));
        tiles_.push_back(std::move(tile));
    };
    for (auto item : firstItems) add({item, {}, {}});
    for (auto item : secondItems) add({item, {}, {}});
    for (const auto& extension : extensions_) add({{}, extension, {}});
    for (auto item : {Item::flexibleSpace, Item::fixedSpace}) add({item, {}, {}});

    paletteContentHeight_ = (row + 1) * rowPitch;
    if (!hasPaletteHeight_ || reduced_ || std::abs(width - lastLayoutWidth_) >= 1.f) {
        targetPaletteHeight_ = paletteContentHeight_;
        paletteHeight_.snap(paletteContentHeight_);
        hasPaletteHeight_ = true;
    } else if (std::abs(targetPaletteHeight_ - paletteContentHeight_) > .5f) {
        targetPaletteHeight_ = paletteContentHeight_;
        paletteHeight_.animateTo(paletteContentHeight_, {.18f, Animation::easeOut()}, reduced_);
    }
    lastLayoutWidth_ = width;
    const float availableHeight = std::max(0.f, pane.bottom() - top - 12);
    nextCard.h = std::min(availableHeight, 236.f + paletteHeight_.value());
    card_ = nextCard;
    const float tighten = std::clamp(236.f + paletteHeight_.value() - card_.h, 0.f, 50.f);
    palette_ = {card_.x + inset, top + 45.f - tighten * .16f, avail,
                std::max(0.f, card_.h - 236.f + tighten)};
    if (revealLocalY && palette_.h > 1.f) {
        if (*revealLocalY < paletteOffset_) paletteOffset_ = *revealLocalY;
        else if (*revealLocalY + rowPitch - 4 > paletteOffset_ + palette_.h)
            paletteOffset_ = *revealLocalY + rowPitch - 4 - palette_.h;
    }
    paletteOffset_ = clampf(paletteOffset_, 0.f, std::max(0.f, paletteContentHeight_ - palette_.h));
    for (auto& tile : tiles_) {
        tile.frame.x += palette_.x;
        tile.frame.y += palette_.y - paletteOffset_;
    }
    defaultStrip_ = {palette_.x, card_.bottom() - 138.f + tighten * .28f, avail, 70.f};
    done_ = {defaultStrip_.right() - 84.f, card_.bottom() - 41.f + tighten * .1f, 84.f, 26.f};
}

void CustomizeSheet::applyReset(BrowserToolbar& toolbar) {
    if (toolbar.customization) toolbar.customization->resetToDefaults();
    if (resetExtensions) resetExtensions();
    if (onChanged) onChanged();
}

bool CustomizeSheet::Tile::inToolbar(const BrowserToolbar& toolbar) const {
    if (native) return !isSpacer(*native) && toolbar.customization &&
                       toolbar.customization->isVisibleInToolbar(*native);
    return extension && extension->visible;
}

bool CustomizeSheet::pressExtension(BrowserToolbar& toolbar) {
    if (!extensionAt) return false;
    auto id = extensionAt(pointer_);
    if (!id) return false;
    auto entry = std::find_if(extensions_.begin(), extensions_.end(),
        [&](const Extension& ext) { return ext.id == *id; });
    if (entry == extensions_.end()) return false;
    const int slot = toolbar.extensions.hit(pointer_);
    if (slot < 0) return false;
    press_.target = Target::tile;
    press_.tile.extension = *entry;
    press_.fromToolbar = true;
    press_.button.frame = toolbar.extensions.cell(slot);
    press_.button.buttons = {toolbar.extensions.buttons[slot]};
    press_.offset = pointer_ - press_.button.frame.center();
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
    if (event.type != E::MouseDown) surface_.input(event);
    if (event.type == E::FocusLost || event.type == E::Cancel) {
        cancelDrag();
        return false;
    }
    if (event.type == E::KeyDown) {
        if (event.keyCode == KeyCode::Escape) {
            if (press_.target != Target::none) cancelDrag();
            else dismiss();
        }
        return true;
    }
    if (event.type != E::MouseDown && event.type != E::MouseMove && event.type != E::MouseUp &&
        event.type != E::Scroll) return true;
    if (commandActive() && event.type != E::MouseMove && event.type != E::MouseUp) return true;
    if (event.type == E::MouseDown) cancelDrag();
    pointer_ = {event.x, event.y};
    if (event.type == E::Scroll) {
        if (palette_.contains(pointer_)) {
            paletteOffset_ = clampf(paletteOffset_ - event.dy * (scrollUsesPoints(event) ? 1.0f : 32.0f),
                0, std::max(0.0f, paletteContentHeight_ - palette_.h));
        }
        return true;
    }

    if (event.type == E::MouseDown) {
        press_.origin = pointer_;
        if (done_.contains(pointer_)) press_.target = Target::done;
        else if (defaultStrip_.contains(pointer_)) {
            press_.target = Target::defaultSet;
            press_.offset = pointer_ - defaultStrip_.center();
        } else if (palette_.contains(pointer_)) {
            for (const auto& tile : tiles_) {
                const auto off = tileOffset(tile);
                const Rect visual{tile.frame.x + off.x, tile.frame.y + off.y, tile.frame.w, tile.frame.h};
                if (visual.contains(pointer_)) {
                    press_.target = Target::tile;
                    press_.tile = tile;
                    press_.offset = pointer_ - Vec2{visual.center().x, visual.y + 18.f};
                    break;
                }
            }
        } else if (toolbar_.contains(pointer_)) {
            if (pressExtension(toolbar)) return true;
            if (auto item = toolbar.customizableItemAt(pointer_)) {
                press_.target = Target::tile;
                press_.tile.native = item;
                press_.button = toolbar.customizationButton(*item);
                if (!press_.button.buttons.empty()) press_.offset = pointer_ - press_.button.frame.center();
                press_.fromToolbar = true;
            }
        } else if (!card_.contains(pointer_)) {
            press_.target = Target::backdrop;
        }
        if (press_.target == Target::none && open_) surface_.input(event);
        return true;
    }

    const Vec2 destination = commandActive() ? pointer_ : Vec2{dragCenter().x, toolbar_.center().y};
    if (event.type == E::MouseMove) {
        const bool wasDragging = press_.dragging;
        if ((press_.target == Target::tile || press_.target == Target::defaultSet) &&
            (pointer_ - press_.origin).len() > (press_.tile.extension ? 4 : 5)) {
            if (!press_.dragging) {
                press_.pickup.center = press_.origin - press_.offset;
                press_.pickup.caption = press_.fromToolbar ? 0.f : 1.f;
                if (!press_.button.buttons.empty())
                    press_.pickup.center = press_.pickup.center + press_.button.buttons.front().movement.offset();
                for (auto it = releases_.begin(); it != releases_.end(); ++it) {
                    if (!it->drag.matches(press_.tile) &&
                        !(it->drag.target == Target::defaultSet && press_.target == Target::defaultSet)) continue;
                    press_.pickup = it->visual();
                    releases_.erase(it);
                    break;
                }
                caption_.snap(press_.pickup.caption);
                lift_.begin(reduced_);
                press_.dragging = true;
            }
        }
        if (press_.dragging) {
            if (commandActive()) resistance_.update(toolbar_, pointer_);
            auto drop = overToolbar(pointer_) ? std::optional<Vec2>{destination} : std::nullopt;
            if (press_.target == Target::tile && (!wasDragging || captionHidden_ != drop.has_value())) {
                captionHidden_ = drop.has_value();
                caption_.animateTo(drop ? 0.f : 1.f, {.12f, Animation::easeOut()}, reduced_);
            }
            if (press_.tile.native && dragNative)
                dragNative(press_.fromToolbar || drop ? press_.tile.native : std::nullopt, drop);
            if (commandActive()) {
                if (drop) press_.outsideSince.reset();
                else if (!press_.outsideSince) press_.outsideSince = dragTime();
            }
            if (press_.tile.extension && previewExtensionDrop)
                previewExtensionDrop(press_.tile.extension->id, drop, press_.fromToolbar);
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
        const bool drop = pressed.dragging && overToolbar(pointer_);
        const bool remove = pressed.dragging && removing();
        const bool returnToPalette = remove && !commandActive() &&
            !(pressed.tile.native && isSpacer(*pressed.tile.native));
        const auto destinationKind = drop || pressed.fromToolbar ? Landing::toolbar : Landing::palette;
        finishDrag(returnToPalette ? Landing::palette : remove ? Landing::remove : destinationKind);
        if (pressed.target == Target::done && done_.contains(pointer_)) dismiss();
        else if (pressed.target == Target::backdrop && !card_.contains(pointer_) && !toolbar_.contains(pointer_)) dismiss();
        else if (pressed.target == Target::defaultSet && drop) applyReset(toolbar);
        else if (pressed.target == Target::tile && pressed.dragging && (drop || remove)) {
            if (pressed.tile.native && toolbar.customization) {
                auto item = *pressed.tile.native;
                if (isSpacer(item) && pressed.fromToolbar)
                    toolbar.moveSpacer(pressed.origin, drop ? std::optional<Vec2>(destination) : std::nullopt);
                else if (drop) toolbar.placeCustomItem(item, destination);
                else toolbar.customization->setVisible(false, item);
            } else if (pressed.tile.extension) {
                const auto& id = pressed.tile.extension->id;
                if (drop && placeExtension) placeExtension(id, destination);
                else if (setExtensionVisible) setExtensionVisible(id, drop);
            }
            if (onChanged) onChanged();
        }
        clearPress();
        return true;
    }
    return true;
}

void CustomizeSheet::drawTile(const ElementContext& c, DrawList& out, Renderer& renderer,
                              const Tile& tile, bool visible, Vec4 clip, TileStyle style,
                              const Press* drag, float lift, float caption) const {
    const bool compact = style != TileStyle::palette;
    const Rect r = tile.frame;
    const bool spacer = tile.native && isSpacer(*tile.native);
    const bool toolbarButton = drag && !drag->button.buttons.empty();
    const float alpha = visible && !spacer ? lerpf(.41f, 1.f, lift) : 1.f;
    const float cx = r.center().x, cy = r.y + 18;
    const auto color = ink(c.darkMode, alpha * .96f);
    const std::string title = tile.native == Item::addressBar ? "Address, Search, and Tabs"
        : tile.native ? toolbarItemLabel(*tile.native) : tile.extension->name;
    constexpr auto weight = FontWeight::Regular;
    constexpr float size = 10.5f;
    const auto split = title.rfind(' ');
    const bool wrap = !compact && split != std::string::npos && tile.native != Item::addressBar &&
        renderer.measureTextWidth(title, size, weight) > std::min(86.f, r.w - 4);
    const auto first = renderer.fitText(wrap ? title.substr(0, split) : title, r.w - 4, size, weight);
    const auto second = wrap ? renderer.fitText(title.substr(split + 1), r.w - 4, size, weight) : std::string{};
    auto pill = [&](float w, float h = 33.f) {
        w = std::min(w, r.w - 2);
        const Rect b{cx - w / 2, cy - h / 2, w, h};
        if (w > 0 && h > 0 && (drag || style == TileStyle::liftedSet)) {
            // Text stays below the original control. A wrapped name never
            // changes the glass footprint or the icon's center.
            const float height = drag && std::abs(w - h) <= 1 ? lerpf(h, w, lift) : h;
            drawGlassButtonFace(c, out, {b.x, cy - height / 2, w, height}, {}, true, clip);
            auto& glass = out.glassOverlay.back();
            glass.transparency = 1 - lift;
            glass.shadowAlpha *= lift;
        }
        if (!spacer && lift < 1) {
            const float opacity = alpha * (1 - lift);
            const auto face = c.darkMode ? Vec4::hex(0x121213, .84f * opacity) : Vec4::hex(0xffffff, .90f * opacity);
            out.uiOverlayRects.push_back(makeRectCmd(c, b, h / 2, face, ink(c.darkMode, .055f * opacity), .5f,
                                                     {}, 0, 0, clip));
        }
        return b;
    };
    auto glyph = [&](const std::string& symbol, float x, float size) {
        putTextCmd(c, out, symbol, x, cy, size, FontWeight::Regular, color, 1, 2, clip);
    };
    if (toolbarButton) {
        // Carry the original glass, dividers, artwork and badges as a unit.
        auto button = drag->button;
        if (button.buttons.size() == 1) button.frame.w = button.frame.h;
        button.frame.x = cx - button.frame.w / 2;
        button.frame.y = cy - button.frame.h / 2;
        for (size_t i = 0; i < button.buttons.size(); ++i) {
            auto& part = button.buttons[i];
            part.movement = {};
            part.placeholder = false;
            part.landingOpacity = tile.native == Item::sidebar && i > 0 ? lift : 1.f;
        }
        DrawList foreground;
        button.draw(c, foreground);
        for (auto& glass : foreground.glassMain) {
            glass.transparency = 1 - lift;
            glass.shadowAlpha *= lift;
        }
        if (lift < 1) {
            const float opacity = alpha * (1 - lift);
            const float paletteW = tile.native == Item::backForward ? 66.f : 34.f;
            const float pw = std::min(lerpf(paletteW, button.frame.w, lift), r.w - 2);
            const float ph = lerpf(33.f, button.frame.h, lift);
            const Rect flat{cx - pw / 2, cy - ph / 2, pw, ph};
            const auto face = c.darkMode ? Vec4::hex(0x121213, .84f * opacity) : Vec4::hex(0xffffff, .90f * opacity);
            out.uiOverlayRects.push_back(makeRectCmd(c, flat, ph / 2, face, ink(c.darkMode, .055f * opacity), .5f,
                                                     {}, 0, 0, clip));
        }
        out.glassOverlay.insert(out.glassOverlay.end(), foreground.glassMain.begin(), foreground.glassMain.end());
        const auto firstRect = out.uiOverlayRects.size();
        out.uiOverlayRects.insert(out.uiOverlayRects.end(), foreground.uiMainRects.begin(), foreground.uiMainRects.end());
        for (auto& image : foreground.images) {
            image.style.layer = ImageLayer::Overlay;
            image.afterRects += firstRect;
            out.images.push_back(std::move(image));
        }
        for (auto& text : foreground.texts) {
            text.tier = 2;
            out.texts.push_back(std::move(text));
        }
    } else if (tile.native == Item::backForward) {
        const auto b = pill(66);
        out.uiOverlayRects.push_back(makeRectCmd(c, {cx, cy-9, 1, 18}, 0, ink(c.darkMode, .32f*alpha), {}, 0, {}, 0, 0, clip));
        glyph("sf:chevron.left", cx - b.w / 4, 14);
        glyph("sf:chevron.right", cx + b.w / 4, 14);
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
        if (drag) pill(34);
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
            const std::string symbol = tile.native ? toolbarItemSymbol(*tile.native) : "puzzlepiece.extension.fill";
            glyph("sf:" + symbol, cx, 16);
        }
    }
    // Only the caption fades at the toolbar boundary. Keep the artwork in
    // the same foreground pass even on the very first frame of pickup.
    const float labelAlpha = alpha * lerpf(.68f, .96f, lift) * caption;
    auto line = [&](const std::string& text, float y) {
        // The caption can cross a page with the opposite appearance.
        // A narrow contrasting shadow follows the glyphs outside the glass.
        if (drag && lift > 0 && labelAlpha > 0) {
            auto shadow = ink(!c.darkMode, labelAlpha * lift * .48f);
            for (Vec2 d : {Vec2{-.7f, .4f}, Vec2{.7f, .4f}, Vec2{0, -.6f}, Vec2{0, 1.f}})
                putTextCmd(c, out, text, cx + d.x, y + d.y, size, weight, shadow, 1, 2, clip);
        }
        putTextCmd(c, out, text, cx, y, size, weight, ink(c.darkMode, labelAlpha), 1, 2, clip);
    };
    line(first, r.y + 44);
    if (wrap) line(second, r.y + 57);
}

void CustomizeSheet::drawDefault(const ElementContext& c, DrawList& out, Renderer& renderer, Rect r, TileStyle style, float lift) const {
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
        drawTile(c, out, renderer, tile, false, clip, style, nullptr, lift);
        x += w;
    }
    if (overflow) {
        const Vec2 center{r.right() - 34, r.center().y - 9};
        const Rect button{center.x-16, center.y-16, 32, 32};
        if (lift > 0) drawGlassButtonFace(c, out, button, {}, true, clip, {}, lift);
        if (lift < 1) out.uiOverlayRects.push_back(makeRectCmd(c, button, 16,
            Vec4::hex(c.darkMode ? 0x171718 : 0xffffff, .85f * (1 - lift))));
        putTextCmd(c, out, "sf:chevron.right.2", center.x, center.y, 14, FontWeight::Regular, ink(c.darkMode), 1, 2, clip);
    }
}

void CustomizeSheet::draw(const ElementContext& c, DrawList& out, Renderer& renderer,
                          BrowserToolbar& toolbar, Rect pane) {
    if (!isOpen()) return;
    layout(c, toolbar, pane);
    if (card_.w <= 0 || card_.h <= 0) return;

    // A pivot 12 / .025 points above the top combines the Swift sheet's
    // 12-point slide and top-centered scale in a single transform.
    const float progress = reveal_.value();
    const float scale = lerpf(.975f, 1.f, progress);
    const PopoverTransform xf{{card_.center().x, card_.y - 12.f / .025f}, scale, progress};
    // The card and its shadow share one transform. Only the scrolling palette clips.
    const ScopedPopoverTransform transition(out, xf);

    surface_.draw(c, out, card_, [&] {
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

        // Only Done and lifted controls refract the finished sheet.
        const DrawList::ScopedOverlayGroup controls(out, DrawList::OverlayLayer::Panel);
        for (const auto& tile : tiles_) {
            float opacity = 1.f;
            for (auto& release : releases_) {
                if (!release.drag.matches(tile)) continue;
                if (release.landing == Landing::palette) {
                    release.target = {tile.frame.center().x, tile.frame.y + 18.f};
                    opacity = 0.f;
                } else if (!release.drag.fromToolbar && tile.native && isSpacer(*tile.native)) {
                    opacity = release.progress.value();
                }
            }
            if (press_.dragging && press_.matches(tile) &&
                !(press_.fromToolbar && tile.native && isSpacer(*tile.native)))
                continue;
            if (opacity <= 0.f) continue;
            Tile drawn = tile;
            const auto off = tileOffset(tile);
            drawn.frame.x += off.x;
            drawn.frame.y += off.y;
            if (drawn.frame.bottom() <= palette_.y || drawn.frame.y >= palette_.bottom()) continue;
            std::optional<ScopedPopoverTransform> fade;
            if (opacity < 1.f) fade.emplace(out, PopoverTransform{{}, 1, opacity});
            drawTile(c, out, renderer, drawn, false, clipOf(palette_));
        }
        if (paletteContentHeight_ > palette_.h && palette_.h > 1) {
            float thumbHeight = std::max(20.0f, palette_.h * palette_.h / paletteContentHeight_);
            float thumbY = palette_.y + (palette_.h - thumbHeight) * paletteOffset_ / (paletteContentHeight_ - palette_.h);
            out.uiOverlayRects.push_back(makeRectCmd(c, {palette_.right() - 3, thumbY, 3, thumbHeight}, 1.5f, ink(c.darkMode, .25f)));
        }
        putTextCmd(c, out, "… or drag the default set into the toolbar.", palette_.x, defaultStrip_.y - 20,
            12, FontWeight::Regular, ink(c.darkMode, .92f), 0, 2, clipOf(card_));
        float stripOpacity = press_.dragging && press_.target == Target::defaultSet ? 0.f : 1.f;
        for (const auto& release : releases_) if (release.drag.target == Target::defaultSet)
            stripOpacity = release.landing == Landing::palette ? 0.f : release.progress.value();
        if (stripOpacity > 0) {
            const ScopedPopoverTransform fade(out, {{}, 1, stripOpacity});
            drawDefault(c, out, renderer, defaultStrip_, TileStyle::defaultSet);
        }
        const float divider = std::round((defaultStrip_.bottom() + done_.y) / 2);
        out.uiOverlayRects.push_back(makeRectCmd(c, {palette_.x, divider, palette_.w, 1}, 0, ink(c.darkMode, .08f)));
        drawGlassCapsuleButton(c, out, done_, "Done", glassPress_.button(c, done_, press_.target == Target::done), true);
    });
}

void CustomizeSheet::drawLifted(const ElementContext& c, DrawList& out, Renderer& renderer,
                                const Press& drag, Visual visual) const {
    const auto pos = visual.center;
    const auto firstGlass = out.glassOverlay.size();
    if (drag.target == Target::defaultSet) {
        const float fit = std::min(1.f, 680.f / std::max(1.f, defaultStrip_.w));
        const float scale = lerpf(1.f, fit, visual.lift);
        const auto center = pos + drag.offset * (1 - scale);
        const ScopedPopoverTransform transform(out, {center, scale, visual.alpha});
        drawDefault(c, out, renderer, {center.x - defaultStrip_.w / 2, center.y - defaultStrip_.h / 2,
                                      defaultStrip_.w, defaultStrip_.h}, TileStyle::liftedSet, visual.lift);
    } else {
        const ScopedPopoverTransform transform(out, {pos, visual.scale, visual.alpha * (1 - .16f * visual.cue)});
        Tile tile = drag.tile;
        const float w = tile.frame.w > 0 ? tile.frame.w : tile.native ? itemWidth(*tile.native) : 92;
        tile.frame = {pos.x - w / 2, pos.y - 18, w, rowPitch - 4};
        drawTile(c, out, renderer, tile, false, {}, TileStyle::palette, &drag, visual.lift, visual.caption);
        if (visual.cue > 0 && out.glassOverlay.size() > firstGlass) {
            const auto& face = out.glassOverlay.back().shapes[0];
            const Vec2 badge{face.cx + face.hx - 5, face.cy - face.hy + 5};
            const ScopedPopoverTransform mark(out, {badge, lerpf(.7f, 1.f, visual.cue), visual.cue});
            out.uiOverlayRects.push_back(makeRectCmd(c, {badge.x - 7, badge.y - 7, 14, 14}, 7, Vec4::hex(0x666666)));
            putTextCmd(c, out, "×", badge.x, badge.y, 12, FontWeight::Medium, Vec4::hex(0xffffff), 1, 2);
        }
    }
    styleFloatingGlass(c, out, firstGlass);
}

void CustomizeSheet::drawDrag(const ElementContext& c, DrawList& out, Renderer& renderer) const {
    if (!animatingDrag()) return;
    auto draw = [&](const Press& drag, Visual visual) {
        const DrawList::ScopedOverlayGroup layer(out, DrawList::OverlayLayer::Popover);
        drawLifted(c, out, renderer, drag, visual);
    };
    for (const auto& release : releases_) draw(release.drag, release.visual());
    if (press_.dragging) draw(press_, draggingVisual());
}

} // namespace safarium
