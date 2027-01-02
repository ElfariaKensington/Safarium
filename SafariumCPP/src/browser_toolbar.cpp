#include "swift_bridge.hpp"
#include "browser_toolbar.hpp"
#include "browser_settings.hpp"
#include "toolbar_menu_style.hpp"
#include "safarium_metrics.hpp"
#include <cctype>
#include <numeric>

namespace safarium {
using namespace lg;
using CustomToolbarItem = ToolbarItem;
namespace {
// GlassToolbarControls and ExtensionsToolbarView use the same CA keyframes.
float customizeWiggle(float seconds) {
    static const auto out = Animation::easeOut();
    static const auto both = Animation::easeInOut();
    static const auto in = Animation::easeIn();
    const float t = std::fmod(seconds, .72f);
    if (t < .18f) return -1.7f * out(t / .18f);
    if (t < .54f) return lerpf(-1.7f, 1.7f, both((t - .18f) / .36f));
    return 1.7f * (1.f - in((t - .54f) / .18f));
}
constexpr auto regular = FontWeight::Regular;
constexpr float longPressDelay = .35f;
constexpr float compactTabLabelMinWidth = 84.f;
constexpr float addressEditDuration = .155f;

// Keep the same shaped glyph run through the fade, including ligatures and
// multi-byte filenames. Only its clip and opacity change at the trailing edge.
void drawAddressLabel(const ElementContext& c, DrawList& out, Renderer& renderer,
                      const std::string& address, float x, float cy, float left, float right) {
    const float width = right - x;
    if (width < 13.f) return;
    const auto fit = fitToolbarLabel(renderer, address, width);
    if (fit == address) {
        drawTabLabel(c, out, fit, x, cy, left, right, true);
        return;
    }
    auto run = fitToolbarLabel(renderer, address, width + 32.f);
    if (run != address && run.ends_with("…")) run.resize(run.size() - std::string_view("…").size());
    if (run.empty()) return;
    const int fade = std::min(16, int(width * .45f));
    const float end = std::floor(right);
    const auto before = out.texts.size();
    drawTabLabel(c, out, run, x, cy, left, end - fade, true);
    if (out.texts.size() == before) return;
    auto slice = out.texts.back();
    const auto alpha = slice.color.w;
    slice.clipRect.z = 1.f;
    for (int i = 0; i < fade; ++i) {
        slice.clipRect.x = end - fade + i;
        slice.color.w = alpha * (1.f - (i + .5f) / fade);
        out.texts.push_back(slice);
    }
}
constexpr auto addressPrompt = "Search or enter website name";

// Match Safari's 12 × 9 page-menu bars (two 12pt bars + one 8pt bar, crisp 1pt stroke).
void drawPageMenuGlyph(const ElementContext& c, DrawList& out, Vec2 center, float opacity) {
    constexpr float stroke = 1.0f;
    const auto ink = toolbarInk(c, opacity);
    for (int row = 0; row < 3; ++row) {
        const float width = row == 2 ? 8.0f : 12.0f;
        const Rect line{center.x - 6.0f, center.y - 4.0f + row * 4.0f - stroke / 2,
                        width, stroke};
        out.uiMainRects.push_back(makeRectCmd(c, line, stroke / 2, ink));
    }
}

void drawReloadGlyph(const ElementContext& c, DrawList& out, Vec2 center, float opacity) {
    // Compensate for sf:arrow.clockwise's top arrowhead overhang so the circular loop aligns with adjacent icons.
    putTextCmd(c, out, "sf:arrow.clockwise", center.x, center.y - .5f, 13.5f, regular, toolbarInk(c, opacity), 1);
}

// Keep the placeholder's existing advance so the magnifier, truncation and
// editor origin stay aligned when switching between focused and resting states.
void styleAddressPrompt(Renderer& renderer, DrawList& out, size_t first) {
    for (auto i = first; i < out.texts.size(); ++i) {
        auto& run = out.texts[i];
        if (run.text.empty() || run.text.starts_with("sf:")) continue;
        const float width = renderer.measureTextWidth(run.text, run.sizePt, run.weight);
        run.weight = FontWeight::Semibold;
        const float boldWidth = renderer.measureTextWidth(run.text, run.sizePt, run.weight);
        if (width > 0 && boldWidth > 0) {
            if (run.drawScaleY <= 0) run.drawScaleY = run.drawScale;
            run.drawScale *= width / boldWidth;
        }
    }
}
ToolbarButton symbol(std::string name, float size = 16) {
    ToolbarButton b;
    b.symbol = "sf:" + name;
    b.size = size;
    return b;
}
std::vector<ToolbarButton> sidebarButtons() {
    std::vector<ToolbarButton> buttons = {symbol("sidebar.left", 16.8f), symbol("chevron.down", 10.5f)};
    buttons[0].opticalOffset = {3, -.5f};
    buttons[0].weight = FontWeight::Medium;
    buttons[0].opacity = 1;
    buttons[0].highlightDiameter = 34;
    buttons[1].highlightDiameter = 34;
    buttons[1].hoverTint = buttons[1].pressedTint = .045f;
    buttons[1].weight = FontWeight::Semibold;
    buttons[1].opticalOffset = {-2, 0};
    return buttons;
}
ElementContext selectedAddressContext(ElementContext context, bool focused) {
    if (focused) {
        context.enableHoverHdrShine = false;
    }
    return context;
}
GlassCmdGPU addressPopoverGlass(const ElementContext &c, Rect box, const GlassStyleOverride &style, float opacity) {
    auto glass = makeGlassCmd(c, box, 22.f, style.variant.value_or(GlassVariant::Menu));
    glass.menuSurface = 1u;
    // Keep the full frost sample. Mixing in the sharp level leaks page text through the panel.
    glass.blurMix = clampf(c.optBlur, 0.f, 1.f);
    glass.refractionAmount = 15.f * c.optRefract;
    glass.refractionHeight = 9.f * c.optBevel;
    glass.bleedAmount = .22f * c.optRefract;
    if (c.darkMode) {
        // Keep Addressbar / Suggestions Popover completely isolated on its own frosted values.
        glass.faceBlack = .11f;
        glass.faceWhite = .64f;
        glass.maxLuma = .285f;
        glass.saturation = 1.33f * c.optSaturation;
        glass.rimHighlightAmount = .22f * c.optRim;
        glass.fillColor = Vec4::rgba(.15f, .16f, .208f, clampf(.34f * c.optFillAlpha, 0.f, .95f));
    } else {
        glass.saturation = 1.22f * c.optSaturation;
        glass.faceBlack = .32f;
        glass.faceWhite = glass.maxLuma = 1.f;
        glass.fillColor = Vec4::rgba(.985f, .985f, 1.f, clampf(.42f * c.optFillAlpha, 0.f, .95f));
        glass.rimHighlightAmount = .56f * c.optRim;
    }

    // The glass shader owns the rim and the shadow, both on the same rounded silhouette.
    glass.shadowOffsetY = 12.f;
    glass.shadowBlur = 40.f;
    glass.shadowAlpha = clampf((c.darkMode ? .27f : .22f) * c.optShadow, 0.f, 1.f);
    applyGlassOverride(glass, style);
    glass.transparency = 1.f - opacity * (1.f - glass.transparency);
    return glass;
}
enum Command {
    TogglePin = 1,
    Duplicate,
    Close,
    CloseOthers,
    CloseLeft,
    CloseRight,
    CloseSelection,
    CloseUnselected,
    ClearSelection,
    PinSelection,
    DuplicateSelection,
    SortTitle,
    SortSite,
    Reload,
    Copy,
    Edit,
    New,
    Sidebar,
    ShowOverview,
    Back,
    Forward,
    RecentBase = 50,
    TabBase = 100
};
} // namespace

Rect ToolbarGroup::cell(int i) const {
    if (i < 0 || i >= int(buttons.size()) || frame.w <= 0) return {};
    if (customCells_.size() == buttons.size()) return customCells_[i];
    if (leadingWidth_ > 0 && buttons.size() == 2)
        return i == 0 ? Rect{frame.x, frame.y, leadingWidth_, frame.h}
                      : Rect{frame.x + leadingWidth_, frame.y, frame.w - leadingWidth_, frame.h};
    float w = frame.w / buttons.size();
    return {frame.x + i * w, frame.y, w, frame.h};
}
int ToolbarGroup::hit(Vec2 p) const {
    if (frame.w <= 0 || !frame.contains(p)) return -1;
    for (int i = 0; i < int(buttons.size()); ++i)
        if (buttons[i].enabled && hitBounds(i).contains(p)) return i;
    return -1;
}
void ToolbarGroup::tick(float dt, int hovered, int pressed, std::optional<Vec2> pointer, bool reducedMotion) {
    for (auto& button : buttons) button.movement.tick(dt, reducedMotion);
    // Retain physical capture across drag-out. Only the local tint disarms.
    bool held = pressed >= 0 && pressed < int(buttons.size());
    press_.tick(dt, held);
    if (held) shineCell_ = pressed;
    else if (press_.lift.value <= .001f) shineCell_ = -1;
    hovered_ = held ? -1 : hovered;
    pressed_ = held && pressed == hovered ? pressed : -1;
    if (held && pointer) {
        const auto bounds = hitBounds(pressed);
        if (!dragMotion_.captured) dragMotion_.onPointerDown(*pointer);
        dragMotion_.onPointerMove(*pointer, bounds.contains(*pointer), bounds);
    } else if (!held && dragMotion_.captured) {
        const auto bounds = hitBounds(shineCell_);
        const auto release = pointer.value_or(dragMotion_.pointer);
        dragMotion_.onPointerUp(release, bounds.contains(release), bounds);
    } else if (held || (shineCell_ < 0 && !dragMotion_.moving())) {
        dragMotion_.reset();
    }
    dragMotion_.step(dt, true, reducedMotion);
}
void ToolbarGroup::draw(const ElementContext &c, DrawList &out, float wiggleTime) const {
    if (buttons.empty() || frame.w <= 1 || surfaceOpacity_ <= .001f) return;
    // A returning single button brings its surface with it. Shared capsules
    // keep their surface while just the returning artwork crossfades.
    float landing = 0;
    for (const auto& b : buttons) if (!b.placeholder) landing = std::max(landing, b.landingOpacity);
    if (landing <= 0) return;
    const float opacity = surfaceOpacity_ * landing;
    const auto surface = out.glassMain.size();
    const auto rects = out.uiMainRects.size();
    auto material = glassStyle;
    const bool standardPill = c.windowActive && !c.custom && !material.variant;
    const bool frostedPill = standardPill && c.frostedToolbar;
    const bool lightPill = standardPill && !c.darkMode;
    if (standardPill && !material.fillColor)
        material.fillColor = safarium::glassButtonWhiteTint(c.darkMode);
    if (frostedPill) {
        if (!material.rimHighlightAmount) material.rimHighlightAmount = (c.darkMode ? .22f : .095f) * c.optRim;
        if (!c.darkMode) {
            if (!material.faceBlack) material.faceBlack = .07f;
            if (!material.shadowAlpha) material.shadowAlpha = .012f * c.optShadow;
        } else {
            if (!material.faceBlack) material.faceBlack = .04f;
            if (!material.faceWhite) material.faceWhite = .76f;
        }
    } else if (lightPill) {
        // Lift the light face without adding an opaque white layer over the page.
        // The small cast shadow is separate from the contact line.
        if (!material.faceWhite) material.faceWhite = 1.05f;
        if (!material.shadowAlpha) material.shadowAlpha = .012f * c.optShadow;
    }
    const bool interactive = material.effectIsInteractive.value_or(true) &&
                             (!c.custom || c.custom->globalGlass.effectIsInteractive.value_or(true));
    // Move the glass and icons together. Only the normal press lift changes the pill's size.
    const auto motion = dragMotion_.effectiveOffset(c.windowActive, interactive);
    auto surfaceFrame = frame;
    surfaceFrame.x += motion.x + edgeOffsets_.x;
    surfaceFrame.w += edgeOffsets_.y - edgeOffsets_.x;
    surfaceFrame.y += motion.y;
    auto transform = drawToolbarSurface(c, out, surfaceFrame, hovered_ >= 0, press_.lift.value, material);
    if (out.glassMain.size() > surface) {
        auto& glass = out.glassMain.back();
        auto& shape = glass.shapes[0];
        if (!dragMotion_.shinePoint && shineCell_ >= 0 && shineCell_ < int(buttons.size())) {
            const auto center = hitBounds(shineCell_).center() + motion;
            glass.pointerX = center.x;
            glass.pointerY = center.y;
        }
        if (frostedPill) {
            // Metal uses the continuous toolbar lip only for these button groups.
            glass.toolbarSurface = 2;
            shape.hx += .5f;
            shape.stretchY = 1.f + glass.pressAmount / frame.h;
            if (c.darkMode && !material.suppressOutline.value_or(false)) glass.tabContact = .68f;
        } else if (lightPill && !material.suppressOutline.value_or(false)) {
            shape.hy += .08f;
        }
        // Pill and circle toolbar controls must stay round under unequal press scales.
        if (!material.cornerRadius && shape.stretchX > 0 && shape.stretchY > 0)
            shape.radius = std::min(shape.hx * shape.stretchX, shape.hy * shape.stretchY) /
                           std::min(shape.stretchX, shape.stretchY);
        dragMotion_.applyShinePoint(glass);
        if (opacity < 1) {
            glass.transparency = 1 - opacity * (1 - glass.transparency);
            glass.shadowAlpha *= opacity;
        }
    } else if (out.uiMainRects.size() > rects) {
        if (!c.windowActive && !c.custom) {
            out.uiMainRects.back().fillColor = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .09f)
                                                          : Vec4::rgba(1.f, 1.f, 1.f, .18f);
            out.uiMainRects.back().borderColor = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .14f)
                                                            : Vec4::rgba(0.f, 0.f, 0.f, .15f);
        }
        out.uiMainRects.back().fillColor.w *= opacity;
        out.uiMainRects.back().borderColor.w *= opacity;
    }
    for (int i = 0; i < int(buttons.size()); ++i) {
        const auto &b = buttons[i];
        if (b.placeholder || b.landingOpacity <= 0) continue;
        std::optional<ScopedPopoverTransform> fade;
        if (b.landingOpacity < 1) fade.emplace(out, PopoverTransform{{}, 1, b.landingOpacity});
        auto r = cell(i);
        auto travel = b.movement.offset();
        r.x += travel.x + motion.x + fixedButtonOffset_;
        r.y += travel.y + motion.y;
        if (separators && i > 0) {
            drawToolbarDivider(c, out, {r.x - .5f, r.center().y - 10, 1, 20});
            out.uiMainRects.back().fillColor.w *= surfaceOpacity_ * clampf(r.w / 37.f, 0, 1);
        }
        if (wiggleTime >= 0) r.x += customizeWiggle(wiggleTime + (singleAction_ ? 0.f : .14f * i));
        if (!b.symbol.empty() && b.symbol.rfind("text:", 0) == 0) {
            const int action = singleAction_ ? 0 : i;
            const bool hot = c.windowActive && action == hovered_;
            const bool down = c.windowActive && action == pressed_;
            if (b.enabled && (hot || down)) {
                const bool tintedActive = c.windowActive && material.variant && *material.variant == GlassVariant::Tinted;
                const float alpha = down ? (tintedActive ? .16f : (c.darkMode ? .14f : .08f))
                                         : (tintedActive ? .10f : (c.darkMode ? .09f : .05f));
                const Vec4 tint = (c.darkMode || tintedActive) ? Vec4::rgba(1.f, 1.f, 1.f, alpha)
                                                               : Vec4::rgba(0.f, 0.f, 0.f, alpha);
                const Rect pillR = (singleAction_ ? surfaceFrame : r).inset(2.f);
                out.uiMainRects.push_back(makeRectCmd(c, pillR, pillR.h * .5f, tint));
            }
            const std::string label = b.symbol.substr(5);
            auto ink = b.foreground.value_or(toolbarInk(c, c.windowActive ? 1.f : .52f));
            ink.w *= b.opacity * (b.enabled ? 1.f : .32f);
            const auto scalePt = [&](float px) {
                return surfaceFrame.center().x + (px - surfaceFrame.center().x) * transform.scale;
            };
            const float cy = r.center().y + b.opticalOffset.y;
            if (!b.leadingSymbol.empty() || !b.trailingSymbol.empty()) {
                const bool tintedActive = c.windowActive && material.variant && *material.variant == GlassVariant::Tinted;
                const Vec4 fgInk = tintedActive ? Vec4::hex(0xffffff) : ink;
                if (!b.leadingSymbol.empty()) {
                    Vec4 leadInk = tintedActive ? Vec4::hex(0xffffff)
                                 : ((c.windowActive && b.leadingColor) ? *b.leadingColor : ink);
                    putTextCmd(c, out, b.leadingSymbol, scalePt(r.x + 17.f), cy, 13.f,
                               FontWeight::Semibold, leadInk, 1, 1, {}, transform.scale);
                }
                putTextCmd(c, out, label, scalePt(r.x + (b.leadingSymbol.empty() ? 14.f : 29.f)), cy, b.size, b.weight, fgInk, 0, 1, {}, transform.scale);
                if (!b.trailingSymbol.empty()) {
                    Vec4 chevInk = tintedActive ? Vec4::rgba(1.f, 1.f, 1.f, .82f)
                                                : toolbarInk(c, c.windowActive ? .55f : .35f);
                    putTextCmd(c, out, b.trailingSymbol, scalePt(r.right() - 12.f), cy + .5f, 8.5f,
                               FontWeight::Semibold, chevInk, 1, 1, {}, transform.scale);
                }
            } else {
                Vec2 pt = r.center() + b.opticalOffset;
                pt.x = scalePt(pt.x);
                putTextCmd(c, out, label, pt.x, pt.y, b.size, b.weight, ink, 1, 1, {}, transform.scale);
            }
        } else {
            const bool hot = c.windowActive && i == hovered_;
            const bool down = c.windowActive && i == pressed_;
            Vec2 center;
            if (frostedPill && !c.darkMode && (hot || down) && !b.highlightColor) {
                ToolbarIcon icon = b;
                // The icon circle stays visible independently of the glass press animation.
                icon.hoverTint = std::min(icon.hoverTint * 1.55f, .062f);
                icon.pressedTint = std::min(icon.pressedTint * 1.25f, .05f);
                center = drawToolbarIcon(c, out, r, icon, hot, down, transform);
            } else {
                center = drawToolbarIcon(c, out, r, b, hot, down, transform);
            }
            float emphasis = c.windowActive && transform.interactive && b.enabled && (hot || down) ? 1.f : 0.f;
            drawToolbarBadge(c, out, center, b.badge, b.badgeColor, emphasis, b.enabled ? 1.f : .32f);
        }
    }
}

BrowserToolbar::BrowserToolbar() {
    transition.duration = .25f;
    // Exact SafariMetrics.swift critically damped spring (ζ=1.0, ω=28.5 rad/s over 0.25s).
    transition.curve = [](float u) {
        constexpr float wt = 28.5f * 0.25f;
        const float denom = 1.f - (1.f + wt) * std::exp(-wt);
        const float x = wt * clampf(u, 0.f, 1.f);
        return clampf((1.f - (1.f + x) * std::exp(-x)) / denom, 0.f, 1.f);
    };
    side_.buttons = sidebarButtons();
    tabs.push_back({"Start Page", {}, {}});
}
bool BrowserToolbar::addressVisible() const {
    return !customization || customization->isVisibleInToolbar(CustomToolbarItem::addressBar);
}

const ToolbarGroup* BrowserToolbar::actionGroupFor(Part part) const {
    switch (part) {
    case Part::Side: return &side_;
    case Part::Profile: return &profile_;
    case Part::Nav: return &nav_;
    case Part::Extension: return &extensions;
    case Part::LeftTools: return &leftTools_;
    case Part::Tools: return &tools_;
    case Part::Privacy: return &privacy_;
    default: return nullptr;
    }
}

std::optional<CustomToolbarItem> BrowserToolbar::actionItem(Hit hit) const {
    if (hit.part == Part::Privacy && hit.i == 0) return CustomToolbarItem::privacyReport;
    const auto* items = hit.part == Part::LeftTools ? &leftActionItems_ :
                        hit.part == Part::Tools ? &rightActionItems_ : nullptr;
    if (!items || hit.i < 0 || hit.i >= int(items->size())) return {};
    return (*items)[hit.i];
}

BrowserToolbar::Hit BrowserToolbar::actionHit(CustomToolbarItem item) const {
    for (int i = 0; i < int(leftActionItems_.size()); ++i)
        if (leftActionItems_[i] == item) return {Part::LeftTools, i};
    for (int i = 0; i < int(rightActionItems_.size()); ++i)
        if (rightActionItems_[i] == item) return {Part::Tools, i};
    if (item == CustomToolbarItem::privacyReport && privacy_.frame.w > 0) return {Part::Privacy, 0};
    return {};
}

BrowserToolbar::Hit BrowserToolbar::popupTrigger() const {
    if (menu_.isOpen()) return menuTrigger_;
    if (downloads.isOpen()) return actionHit(CustomToolbarItem::downloads);
    if (privacyPopoverOpen && privacyPopoverOpen()) return actionHit(CustomToolbarItem::privacyReport);
    return {};
}

Rect BrowserToolbar::actionButtonFrame(CustomToolbarItem item) const {
    auto hit = actionHit(item);
    const auto* group = actionGroupFor(hit.part);
    return group ? group->cell(hit.i) : Rect{};
}

Rect BrowserToolbar::downloadButton() const {
    return actionButtonFrame(CustomToolbarItem::downloads);
}

Rect BrowserToolbar::clusterFrame(CustomToolbarItem item) const {
    switch (item) {
    case CustomToolbarItem::sidebar: return side_.frame;
    case CustomToolbarItem::backForward: return nav_.frame;
    case CustomToolbarItem::privacyReport: return privacy_.frame;
    default: return {};
    }
}

float BrowserToolbar::buildActions(ToolbarGroup& group, const std::vector<CustomToolbarItem>& items) {
    group.buttons.clear();
    for (auto item : items) {
        ToolbarButton b = symbol(safarium::toolbarItemSymbol(item), 16);
        b.toolTip = safarium::toolbarItemLabel(item);
        b.hoverTint = b.pressedTint = .075f;
        switch (item) {
        case CustomToolbarItem::downloads: {
            bool unknown = false;
            const bool activeDl = downloads.activeProgress(unknown) >= 0.f;
            if (activeDl) {
                b.symbol = "sf:arrow.down";
                b.size = 9.5f;
                b.weight = FontWeight::Medium;
            }
            b.opticalOffset = {2.f, 0};
            b.toolTip = "Show downloads";
            break;
        }
        case CustomToolbarItem::share:
            b.enabled = canShare && (!overviewActive || customizing); b.size = 15.5f; b.opticalOffset = {1.f, -1.65f}; break;
        case CustomToolbarItem::newTab:
            b.size = 17; b.opacity = 1; b.opticalOffset = {-.7f, -.75f}; b.toolTip = "New tab"; break;
        case CustomToolbarItem::tabOverview:
            b.size = 15.5f; b.opticalOffset = {-1.15f, .25f}; b.toolTip = "Show tab overview"; break;
        case CustomToolbarItem::privacyReport:
            b.enabled = !overviewActive || customizing;
            b.size = 15.f; b.opticalOffset = {.5f, .5f};
            if (b.enabled && privacyShieldTint) {
                b.foreground = privacyShieldTint();
                if (b.foreground) b.opacity = 1.f;
            }
            b.toolTip = privacyShieldToolTip ? privacyShieldToolTip() : "Privacy Report";
            break;
        default: break;
        }
        b.placeholder = draggedItem == item;
        group.buttons.push_back(std::move(b));
    }
    return group.buttons.empty() ? 0.f : (group.buttons.size() == 1 ? 36.f : group.buttons.size() * 36.f + 4.f);
}

// Native buttons only serve as landmarks. Reserve an independent capsule
// beside them, with hysteresis when crossing a boundary during a drag.
std::string BrowserToolbar::extensionDropZone(float x, const std::string& previous) const {
    const auto prior = ExtensionToolbarLayout::standaloneZone(previous);
    if (tools_.frame.w > 1 && x >= tools_.frame.x - (prior == "trailing" ? 8 : 2))
        return "trailing";
    if (nav_.frame.w > 1 && nav_.frame.center().x < track_.center().x &&
        x < nav_.frame.x + (prior == "afterSidebar" ? 8 : -2)) return "afterSidebar";
    const bool fromRight = prior == "rightOfAddressBar" || prior == "trailing";
    return x < addressPanel().center().x + (fromRight ? -6 : 6) ? "leftOfAddressBar" : "rightOfAddressBar";
}

void BrowserToolbar::layoutExtensionClusters(float& left, float& right, float defaultWidth, float gap) {
    extensionClusters_.clear();
    extensions.customCells_.clear();
    extensions.frame = {};
    if (extensions.buttons.empty() || right - left - defaultWidth < 172) return;
    auto single = [&] {
        extensions.frame = {left, 8, defaultWidth, 36};
        left += defaultWidth + gap;
    };
    if (extensionZones.size() != extensions.buttons.size() ||
        std::all_of(extensionZones.begin(), extensionZones.end(), [](const auto& z) { return z == "leftOfAddressBar"; }))
        return single();

    std::vector<int> after, beforeAddress, afterAddress, trailing;
    for (int i = 0; i < int(extensionZones.size()); ++i) {
        const auto zone = ExtensionToolbarLayout::standaloneZone(extensionZones[i]);
        if (zone != extensionZones[i]) extensionZones[i] = zone;
        if (zone == "afterSidebar" && nav_.frame.w > 1 && nav_.frame.right() <= left) after.push_back(i);
        else if (zone == "rightOfAddressBar") afterAddress.push_back(i);
        else if (zone == "trailing") trailing.push_back(i);
        else beforeAddress.push_back(i);
    }
    auto width = [](const auto& ids) { return 32.f * ids.size(); };
    auto pad = [](const auto& ids) { return ids.size() == 1 ? 4.f : 8.f; };
    float reserved = width(extensionZones);
    for (auto* ids : {&after, &beforeAddress, &afterAddress, &trailing})
        if (!ids->empty()) reserved += pad(*ids) + 8.f;
    if (right - left - reserved < 172) return single();

    // Preserve logical button indices for menus, hover, badges and popup anchors.
    extensions.customCells_.resize(extensionZones.size());
    auto add = [&](const std::vector<int>& ids, float x, Surface surface) {
        Rect frame{x, 8, width(ids) + pad(ids), 36};
        x += pad(ids) * .5f;
        for (int i : ids) {
            extensions.customCells_[i] = {x, 8, 32, 36};
            x += 32;
        }
        if (extensions.frame.w == 0) extensions.frame = frame;
        else {
            float end = std::max(extensions.frame.right(), frame.right());
            extensions.frame.x = std::min(extensions.frame.x, frame.x);
            extensions.frame.w = end - extensions.frame.x;
        }
        extensionClusters_.push_back({frame, surface, ids});
    };
    if (!after.empty()) {
        const float x = nav_.frame.x;
        const float amount = width(after) + pad(after) + 7.5f;
        for (auto* group : {&side_, &nav_, &privacy_, &leftTools_})
            if (group->frame.w > 0 && group->frame.x >= x && group->frame.x < left) group->frame.x += amount;
        left += amount;
        add(after, x, Surface::AfterSidebar);
    }
    if (!beforeAddress.empty()) {
        add(beforeAddress, left, Surface::BeforeAddress);
        left += width(beforeAddress) + pad(beforeAddress) + gap;
    }
    if (!trailing.empty()) {
        float amount = width(trailing) + pad(trailing) + 7.5f;
        right -= amount;
        if (tools_.frame.w > 0) tools_.frame.x -= amount;
        add(trailing, tools_.frame.w > 0 ? tools_.frame.right() + 7.5f : right + 7.5f, Surface::Trailing);
    }
    if (!afterAddress.empty()) {
        right -= width(afterAddress) + pad(afterAddress);
        add(afterAddress, right, Surface::AfterAddress);
        right -= gap;
    }
}

Vec2 BrowserToolbar::SurfaceMotion::update(Vec2 next, bool animate) {
    if (!animate || edges.y <= edges.x || next.y <= next.x) travel = {};
    else if ((edges - next).lenSq() > .01f) travel.start(edges + travel.offset() - next);
    edges = next;
    return travel.offset();
}

void BrowserToolbar::layoutCustomizationMotion(float& left, float& right, bool animate) {
    // Logical cells stay at their destinations for hit tests. Move both ends
    // of each visible capsule with the same easing as the adjacent buttons.
    std::array<Rect, static_cast<size_t>(Surface::Count)> frames{};
    auto index = [](Surface key) { return static_cast<size_t>(key); };
    frames[index(Surface::Side)] = side_.frame;
    frames[index(Surface::Nav)] = nav_.frame;
    frames[index(Surface::Profile)] = profile_.frame;
    frames[index(Surface::Privacy)] = privacy_.frame;
    frames[index(Surface::LeftTools)] = leftTools_.frame;
    frames[index(Surface::Tools)] = tools_.frame;
    frames[index(Surface::TabArea)] = {left, 0, right - left, 0};
    if (extensionClusters_.empty()) frames[index(Surface::BeforeAddress)] = extensions.frame;
    for (const auto& cluster : extensionClusters_) frames[index(cluster.surface)] = cluster.frame;
    for (size_t i = 0; i < frames.size(); ++i)
        surfaces_[i].update({frames[i].x, frames[i].right()}, animate);

    auto offset = [&](Surface key) { return surfaces_[index(key)].travel.offset(); };
    auto fixed = [&](ToolbarGroup& group, Surface key) {
        group.edgeOffsets_ = offset(key);
        group.fixedButtonOffset_ = group.edgeOffsets_.x;
    };
    fixed(side_, Surface::Side);
    fixed(nav_, Surface::Nav);
    fixed(profile_, Surface::Profile);
    fixed(privacy_, Surface::Privacy);
    leftTools_.edgeOffsets_ = offset(Surface::LeftTools);
    tools_.edgeOffsets_ = offset(Surface::Tools);
    extensions.edgeOffsets_ = offset(Surface::BeforeAddress);
    const auto area = offset(Surface::TabArea);
    left += area.x;
    right += area.y;
}

void BrowserToolbar::drawExtensionClusters(const ElementContext& c, const ElementContext& side, DrawList& out) const {
    side_.draw(side, out, wiggleTime(0));
    profile_.draw(c, out, wiggleTime(.30f));
    nav_.draw(c, out, wiggleTime(.14f));
    tools_.draw(c, out, wiggleTime(.30f));
    if (extensionClusters_.empty()) return extensions.draw(c, out, wiggleTime(.08f));
    float extensionPhase = .08f;
    for (const auto& cluster : extensionClusters_) {
        ToolbarGroup group;
        group.frame = cluster.frame;
        group.edgeOffsets_ = surfaces_[static_cast<size_t>(cluster.surface)].travel.offset();
        for (int i : cluster.slots) {
            if (extensions.hovered_ == i) group.hovered_ = int(group.buttons.size());
            if (extensions.pressed_ == i) group.pressed_ = int(group.buttons.size());
            if (extensions.shineCell_ == i && (extensions.pressed_ == i || group.pressed_ < 0)) {
                group.shineCell_ = int(group.buttons.size());
                group.press_ = extensions.press_;
                group.dragMotion_ = extensions.dragMotion_;
            }
            group.customCells_.push_back(extensions.cell(i));
            group.buttons.push_back(extensions.buttons[i]);
        }
        group.draw(c, out, wiggleTime(extensionPhase));
        extensionPhase += .14f;
    }
}

void BrowserToolbar::layoutCustomizedGroups(float w, float slide, float& left, float& right) {
    const auto& model = *displayedToolbar();
    constexpr float spacing = 7.5f;
    const bool sideOnLeft = std::find(model.leftClusters.begin(), model.leftClusters.end(),
                                     CustomToolbarItem::sidebar) != model.leftClusters.end();
    const bool sidebarHeader = sidebarVisible && sideOnLeft;
    const float sideW = model.isVisibleInToolbar(CustomToolbarItem::sidebar) ? side_.frame.w : 0;
    const float navW = nav_.frame.w;
    const float privacyW = model.showsStandalonePrivacyShield() ? 36 : 0;
    side_.frame.w = 0;
    nav_.frame.w = 0;
    privacy_.buttons = {symbol("shield.lefthalf.filled", 15)};
    privacy_.buttons.front().enabled = !overviewActive || customizing;
    privacy_.buttons.front().opticalOffset = {.5f, .5f};
    privacy_.buttons.front().toolTip = privacyShieldToolTip ? privacyShieldToolTip() : "Privacy Report";
    if (privacyW > 0 && privacy_.buttons.front().enabled && privacyShieldTint) {
        auto& shield = privacy_.buttons.front();
        shield.foreground = privacyShieldTint();
        if (shield.foreground) shield.opacity = 1.f;
    }
    privacy_.frame = {};
    float leftW = buildActions(leftTools_, leftActionItems_);
    float rightW = buildActions(tools_, rightActionItems_);
    leftTools_.frame = {};
    tools_.frame = {};

    const float leadingInset = nativeFullScreen ? lerpf(12.f, 95.f, clampf(fullScreenTitlebarReveal, 0.f, 1.f)) : 95.f;
    left = lerpf(leadingInset, safarium::Metrics::kSidebarWidth + 8, slide);
    right = w - 8.5f;
    auto widthFor = [&](CustomToolbarItem item) {
        switch (item) {
        case CustomToolbarItem::sidebar: return sideW;
        case CustomToolbarItem::backForward: return navW;
        case CustomToolbarItem::privacyReport: return privacyW;
        default: return 0.f;
        }
    };
    auto gapFor = [&](CustomToolbarItem item) {
        return item == CustomToolbarItem::backForward ? spacing * navigationReveal_.value() : spacing;
    };
    // In a narrow window reserve the minimum active slot before allocating action capsules.
    const float profileW = profile_.frame.w > 1.f ? profile_.frame.w : 0.f;
    float fixed = profileW > 0.f ? (profileW + spacing) : 0.f;
    for (auto item : model.leftClusters) {
        if (item == CustomToolbarItem::sidebar && sidebarHeader) continue;
        if (const float width = widthFor(item); width > 0) fixed += width + gapFor(item);
    }
    for (auto item : model.rightClusters)
        if (const float width = widthFor(item); width > 0) fixed += width + gapFor(item);
    const float actionSpace = std::max(0.f, right - left - fixed - 46 -
        (leftW > 0 ? spacing : 0) - (rightW > 0 ? spacing : 0));
    if (leftW + rightW > actionSpace) {
        const float ratio = actionSpace / (leftW + rightW);
        leftW *= ratio;
        rightW *= ratio;
    }
    auto setFrame = [&](CustomToolbarItem item, Rect frame) {
        switch (item) {
        case CustomToolbarItem::sidebar: side_.frame = frame; break;
        case CustomToolbarItem::backForward: nav_.frame = frame; break;
        case CustomToolbarItem::privacyReport: privacy_.frame = frame; break;
        default: break;
        }
    };
    bool placedProfile = (profileW <= 0.f);
    for (auto item : model.leftClusters) {
        float width = widthFor(item);
        if (width <= 0) continue;
        if (item == CustomToolbarItem::sidebar && sidebarHeader) {
            // The leading sidebar control moves inside the docked pane.
            const float openX = safarium::Metrics::kSidebarWidth - safarium::Metrics::kSidebarHeaderPadR
                                - safarium::Metrics::kSidebarHeaderCapW;
            setFrame(item, {lerpf(leadingInset, openX, slide), 8, width, 36});
            // Keep the track clear of a pane that is still sliding in.
            left = std::max(left, side_.frame.right() + spacing);
        } else {
            setFrame(item, {left, 8, width, 36});
            left += width + gapFor(item);
        }
        if (!placedProfile && item == CustomToolbarItem::sidebar) {
            profile_.frame = {left, 8, profileW, 36};
            left = profile_.frame.right() + spacing;
            placedProfile = true;
        }
    }
    if (!placedProfile) {
        profile_.frame = {left, 8, profileW, 36};
        left = profile_.frame.right() + spacing;
    }
    if (leftW > 0) {
        leftTools_.frame = {left, 8, leftW, 36};
        left += leftW + spacing;
    }
    for (auto iter = model.rightClusters.rbegin(); iter != model.rightClusters.rend(); ++iter) {
        float width = widthFor(*iter);
        if (width <= 0) continue;
        right -= width;
        setFrame(*iter, {right, 8, width, 36});
        right -= gapFor(*iter);
    }
    if (rightW > 0) {
        right -= rightW;
        tools_.frame = {right, 8, rightW, 36};
        right -= spacing;
    }
}

void BrowserToolbar::setOverviewActive(bool active, bool snapNavigation) {
    overviewActive = active;
    if (snapNavigation) snapOverviewNavigation_ = true;
}

int BrowserToolbar::navigationButtonCount() const {
    if (overviewActive && !customizing) return 0;
    const auto* model = displayedToolbar();
    const bool navigationVisible = !model || model->isVisibleInToolbar(CustomToolbarItem::backForward);
    const bool forceArrows = customizing || standaloneAddress();
    return !navigationVisible ? 0 : (canGoForward || forceArrows) ? 2 : canGoBack ? 1 : 0;
}

void BrowserToolbar::layout(float w, float h) {
    float inset = sidebarVisible ? clampf(sidebarInset,0,std::max(0.f,w-416)) : 0.f;
    bool resized = w != width_ || h != height_ || inset != contentLeft_;
    const bool tabLayoutChanged = tabLayout != previousTabLayout_;
    if (tabLayoutChanged) restingTabColor_ = {};
    previousTabLayout_ = tabLayout;
    const bool snapOverviewNav = std::exchange(snapOverviewNavigation_, false);
    const bool customizationChanged = customization != lastCustomization_ ||
        (customization && customization->revision != customizationRevision_);
    lastCustomization_ = customization;
    customizationRevision_ = customization ? customization->revision : 0;
    contentLeft_ = inset;
    if (resized || tabLayoutChanged || customizationChanged || closeOffsets_.size() != tabs.size()) {
        dropFromSlots_.clear();
        reorderLift_.reset();
        if (externalDropIndex_ >= 0) {
            externalDropIndex_ = -1;
            externalDropSlots_.clear();
            externalDropTargets_.clear();
            externalDropSlot_ = {};
        }
    }
    if (closeOffsets_.size() != tabs.size()) {
        // A page can open a tab asynchronously while an indexed menu is visible.
        dismissTabPreview();
        menu_.close();
        if (down_.part == Part::MiddleClose) cancel();
    }
    if (resized || tabLayoutChanged || customizationChanged || (down_.part == Part::Tab && closeOffsets_.size() != tabs.size())) {
        dismissTabPreview();
        departing_ = -1;
        menu_.close();
        cancel();
    }
    width_ = w;
    height_ = h;
    if (tabs.empty()) tabs.push_back({"Start Page", {}, {}});
    selected = std::clamp(selected, 0, int(tabs.size()) - 1);
    const float slide = clampf(inset / safarium::Metrics::kSidebarWidth, 0, 1);
    const float cross = clampf((slide - .45f) / .45f, 0, 1);
    const auto* model = displayedToolbar();
    const bool sidebarOnLeft = !model || std::find(model->leftClusters.begin(), model->leftClusters.end(),
                                                            CustomToolbarItem::sidebar) != model->leftClusters.end();
    const bool header = sidebarOnLeft && cross >= .5f;
    const bool wantProfilePill = profileBadge.visible && !profileBadge.name.empty() && !privateMode && !overviewActive;
    const bool wantPrivateLabel = privateMode && !header;
    if (sidebarHeader_ != header || sidebarPrivateLabel_ != wantPrivateLabel ||
        (wantProfilePill && !header && side_.buttons.size() != 1) ||
        (!wantProfilePill && !wantPrivateLabel && !header && side_.buttons.size() != 2)) {
        sidebarHeader_ = header;
        sidebarPrivateLabel_ = wantPrivateLabel;
        side_.singleAction_ = wantPrivateLabel;
        if (sidebarHeader_) {
            side_.buttons = {symbol("plus.square.on.square", 16), symbol("sidebar.left", 16)};
            side_.leadingWidth_ = 0;
        } else if (wantPrivateLabel) {
            ToolbarButton sb = symbol("sidebar.left", 16.8f);
            sb.weight = FontWeight::Medium;
            sb.opticalOffset = {0.f, -.5f};
            sb.opacity = 1.f;
            sb.highlightDiameter = 34.f;
            sb.hoverTint = sb.pressedTint = 0.f;
            ToolbarButton labelBtn;
            labelBtn.symbol = "text:Private";
            labelBtn.size = 13.5f;
            labelBtn.weight = FontWeight::Semibold;
            labelBtn.opacity = .92f;
            labelBtn.opticalOffset = {-2.f, 0.f};
            labelBtn.highlightDiameter = 34.f;
            labelBtn.toolTip = "Private Browsing";
            side_.buttons = {std::move(sb), std::move(labelBtn)};
            side_.leadingWidth_ = 38.f;
        } else if (wantProfilePill) {
            ToolbarButton sb = symbol("sidebar.left", 16.8f);
            sb.weight = FontWeight::Medium;
            sb.opticalOffset = {0.f, -.5f};
            sb.opacity = 1.f;
            sb.highlightDiameter = 34.f;
            sb.toolTip = "Show sidebar";
            side_.buttons = {std::move(sb)};
            side_.leadingWidth_ = 0;
        } else {
            side_.buttons = sidebarButtons();
            side_.leadingWidth_ = 0;
        }
    }
    const bool sidebarEnabled = !overviewActive || customizing;
    if (sidebarHeader_) {
        if (side_.buttons.size() > 1) side_.buttons[1].enabled = sidebarEnabled;
    } else {
        if (!side_.buttons.empty()) side_.buttons[0].enabled = sidebarEnabled;
        if (sidebarPrivateLabel_ && side_.buttons.size() > 1) side_.buttons[1].enabled = sidebarEnabled;
    }
    const float openX = safarium::Metrics::kSidebarWidth - safarium::Metrics::kSidebarHeaderPadR
                        - safarium::Metrics::kSidebarHeaderCapW;
    const float closedSideW = wantPrivateLabel ? 104.f : (wantProfilePill ? 36.f : 64.f);
    const float leadingInset = nativeFullScreen ? lerpf(12.f, 95.f, clampf(fullScreenTitlebarReveal, 0.f, 1.f)) : 95.f;
    side_.frame = {lerpf(leadingInset, openX, slide), 8, sidebarOnLeft ? lerpf(closedSideW, 72, cross) : closedSideW, 36};
    float left = leadingInset + closedSideW + 7.5f;
    left = lerpf(left, safarium::Metrics::kSidebarWidth + 8, slide);
    profile_.frame = {};
    profile_.buttons.clear();
    const bool wantProfile = profileBadge.visible && !profileBadge.name.empty() && !privateMode && !overviewActive;
    const int pTarget = wantProfile ? 1 : 0;
    const bool snapProf = profileTarget_ < 0 || reducedMotion_ || tabLayoutChanged ||
                          customizationChanged || customizing || !active_;
    if (snapProf || pTarget != profileTarget_) {
        const Playback pb = wantProfile
            ? Playback{.22f, Animation::timingCurve(.16f, 1.f, .30f, 1.f)}
            : Playback{.18f, Animation::easeOut()};
        profileReveal_.animateTo(wantProfile ? 1.f : 0.f, pb, snapProf);
        profileTarget_ = pTarget;
    }
    const float profReveal = clampf(profileReveal_.value(), 0.f, 1.f);
    profile_.surfaceOpacity_ = profReveal;
    if (profReveal > 0.01f && !profileBadge.name.empty()) {
        const float textW = lastRenderer_
            ? lastRenderer_->measureTextWidth(profileBadge.name, 12.5f, FontWeight::Medium)
            : float(profileBadge.name.size()) * 7.f;
        const float iconPad = profileBadge.symbol.empty() ? 38.f : 54.f;
        const float fullPillW = std::clamp(std::ceil(textW + iconPad), 60.f, 156.f);
        // Keep full pill width while fading opacity so the icon, label, and chevron never squish.
        profile_.frame = {left, 8, fullPillW, 36};
        const float textMaxW = std::max(0.f, fullPillW - (profileBadge.symbol.empty() ? 32.f : 48.f));
        const std::string label = lastRenderer_ && textW > textMaxW
            ? lastRenderer_->fitText(profileBadge.name, textMaxW, 12.5f, FontWeight::Medium)
            : profileBadge.name;
        ToolbarButton btn;
        btn.symbol = "text:" + label;
        btn.size = 12.5f;
        btn.weight = FontWeight::Medium;
        btn.opacity = profReveal;
        btn.enabled = wantProfile && profReveal > 0.5f;
        btn.leadingSymbol = profileBadge.symbol;
        Vec4 lc = Vec4::hex(profileBadge.colorHex);
        lc.w *= profReveal;
        btn.leadingColor = lc;
        btn.trailingSymbol = "sf:chevron.down";
        btn.hoverTint = 0.f;
        btn.pressedTint = 0.f;
        btn.toolTip = "Profile: " + profileBadge.name;
        profile_.glassStyle = {};
        profile_.buttons.push_back(std::move(btn));
        left += (fullPillW + 7.5f) * (overviewActive ? 0.f : profReveal);
    }
    nav_.buttons.clear();
    nav_.separators = true;
    const int target = navigationButtonCount();
    const bool snap = navigationTarget_ < 0 || reducedMotion_ || tabLayoutChanged ||
                      customizationChanged || customizing || !active_ || snapOverviewNav;
    // History notifications often repeat during a load. Retarget only on a
    // real change, starting at the current presentation on a quick reversal.
    if (snap || target != navigationTarget_) {
        const Playback glide{.25f, Animation::timingCurve(.16f, 1.f, .30f, 1.f)};
        navigationReveal_.animateTo(target ? 1.f : 0.f, glide, snap);
        forwardReveal_.animateTo(target == 2 ? 1.f : 0.f, glide, snap);
        navigationOpacity_.animateTo(target ? 1.f : 0.f,
            target ? glide : Playback{.10f, Animation::easeOut()}, snap);
        navigationTarget_ = target;
    }
    const float back = navigationReveal_.value(), forward = forwardReveal_.value();
    nav_.leadingWidth_ = 36 * back + forward;
    nav_.surfaceOpacity_ = navigationOpacity_.value();
    if (back > 0) {
        nav_.buttons.push_back(symbol("chevron.left", 15.5f));
        auto& arrow = nav_.buttons.back();
        arrow.enabled = canGoBack && target && back > .5f;
        arrow.opacity *= nav_.surfaceOpacity_;
        arrow.opticalOffset = {.5f, -.5f};
        if (forward > 0) {
            nav_.buttons.push_back(symbol("chevron.right", 15.5f));
            auto& next = nav_.buttons.back();
            next.enabled = canGoForward && target == 2 && forward > .5f;
            next.opacity *= nav_.surfaceOpacity_ * forward;
            next.size *= forward;
        }
    }
    nav_.frame = {left, 8, 36 * back + 38 * forward, 36};
    if (nav_.frame.w) left = nav_.frame.right() + 7 * back;
    struct ActionPosition { CustomToolbarItem item; Vec2 center; ToolbarButton::Movement motion; };
    std::vector<ActionPosition> previousActions;
    auto visitActions = [&](auto visit) {
        if (!customizing || reducedMotion_) return;
        for (auto* group : {&leftTools_, &tools_}) {
            const auto& items = group == &leftTools_ ? leftActionItems_ : rightActionItems_;
            for (int i = 0; i < int(items.size()) && i < int(group->buttons.size()); ++i)
                if (group->cell(i).w > 0) visit(items[i], group->cell(i).center(), group->buttons[i].movement);
        }
    };
    visitActions([&](auto item, Vec2 center, auto motion) { previousActions.push_back({item, center, motion}); });
    leftActionItems_.clear();
    rightActionItems_.clear();
    leftTools_.frame = {};
    privacy_.frame = {};
    spacerFrames_.clear();
    if (model) {
        leftActionItems_ = model->leftActionOrder;
        rightActionItems_ = model->rightActionOrder;
        const bool activeDownload = std::any_of(downloads.entries.begin(), downloads.entries.end(), [](const auto& entry) {
            return entry.progress < 1;
        });
        if (draggedItem != CustomToolbarItem::downloads && !model->isVisibleInToolbar(CustomToolbarItem::downloads) &&
            (activeDownload || downloads.isOpen()))
            rightActionItems_.insert(rightActionItems_.begin(), CustomToolbarItem::downloads);
    } else {
        if (showDownloads) rightActionItems_.push_back(CustomToolbarItem::downloads);
        rightActionItems_.insert(rightActionItems_.end(), {CustomToolbarItem::share, CustomToolbarItem::newTab, CustomToolbarItem::tabOverview});
    }
    float right = 0;
    if (customization) {
        layoutCustomizedGroups(w, slide, left, right);
    } else {
        float tw = buildActions(tools_, rightActionItems_);
        tools_.frame = {w - 8.5f - tw, 8, tw, 36};
        right = tools_.frame.x;
    }
    if (actionHit(CustomToolbarItem::downloads).part == Part::Empty) downloads.close();
    float ew = extensions.buttons.empty() ? 0.f : (extensions.buttons.size() == 1 ? 36.f : extensions.buttons.size() * 32.f + (extensions.buttons.size() == 2 ? 9.f : 8.f));
    if (nav_.frame.w > 0) {
        nav_.frame.h = std::min(nav_.frame.w, 36.f * lerpf(.84f, 1.f, back));
        nav_.frame.y = 26 - nav_.frame.h / 2;
        nav_.buttons.front().size *= nav_.frame.h / 36;
    }
    if (extensions.buttons.size() == 2) ew += .5f * forward;
    // Customized groups reserve 7.5 pt between capsules. Complete the
    // 10 pt field margin on both sides after placing extension groups.
    const float gap = customization ? 10.f - Metrics::kToolbarGroupGap : 10.f;
    for (auto& b : side_.buttons) b.placeholder = draggedItem == CustomToolbarItem::sidebar;
    for (auto& b : nav_.buttons) b.placeholder = draggedItem == CustomToolbarItem::backForward;
    for (auto& b : privacy_.buttons) b.placeholder = draggedItem == CustomToolbarItem::privacyReport;
    layoutExtensionClusters(left, right, ew, customization ? Metrics::kToolbarGroupGap : gap);
    if (customization) left += gap;
    // Compare final cells on both sides. Comparing an already shifted cell
    // with its pre-extension position accumulates the entire extension width
    // on every layout, even when the pointer is stationary.
    visitActions([&](auto item, Vec2 center, auto& motion) {
        for (auto& old : previousActions) if (old.item == item) {
            motion = old.motion;
            if ((old.center - center).lenSq() > .01f)
                motion.start(old.center + motion.offset() - center);
            break;
        }
    });
    if (customization) {
        // Custom spaces reserve fixed points beside the address capsule.
        const float extraLeft = customization->leftSpacerExtraWidth();
        const float extraRight = customization->rightSpacerExtraWidth();
        // Keep at least an active address slot while the toolbar is crowded.
        const float room = std::max(0.f, right - left - 46);
        const float total = extraLeft + extraRight;
        const float scale = total > 0 ? std::min(1.f, room / total) : 1;
        for (auto item : customization->leftSpacers()) {
            float width = (item == CustomToolbarItem::flexibleSpace ? 56 : 24) * scale;
            spacerFrames_.push_back({item, {left, 8, width, 36}});
            left += width;
        }
        for (auto item : customization->rightSpacers()) {
            float width = (item == CustomToolbarItem::flexibleSpace ? 56 : 24) * scale;
            right -= width;
            spacerFrames_.push_back({item, {right, 8, width, 36}});
        }
        if (!addressVisible()) {
            editing_ = false;
            addressSlide_.elapsed = 0;
            dismissTabPreview();
        }
    }
    layoutCustomizationMotion(left, right, customizing && !reducedMotion_ && !resized && !tabLayoutChanged);

    // CompactTabAddressBar.computeFillWidth and computeTrackCenterOffset.
    using namespace safarium::Metrics;
    const float available = std::max(1.f, std::floor(right - left - gap));
    const float content = w - contentLeft_;
    const bool standalone = standaloneAddress();
    auto computeSpanTrack = [&](float nat) -> Rect {
        const float span = std::min(available, nat);
        const float travel = std::floor((available - span) / 2);
        const float offset = std::round(contentLeft_ + content / 2 - (left + available / 2));
        const float x = left + std::round((available - span) / 2 + clampf(offset, -travel, travel));
        return {x, kControlTopY, span, kControlHeight};
    };

    // Always compute the normal (non-distraction) track & slots so entering/exiting
    // Hide Distracting Items smoothly morphs between live geometry and the 428pt pill.
    normalVisible_ = standalone ? 1 : std::min(int(tabs.size()), std::max(1, 1 + int((available - 46) / 25)));
    normalFirst_ = standalone ? selected : std::clamp(first_, std::max(0, selected - normalVisible_ + 1),
                                                      std::min(selected, int(tabs.size()) - normalVisible_));
    auto pinned = [&](int i) { return tabs[i].pinned && i != selected; };
    int pins = 0;
    for (int i = normalFirst_; i < normalFirst_ + normalVisible_; ++i) pins += pinned(i);
    const int regularCount = normalVisible_ - pins;
    const float gaps = (pins ? kTabPinnedGroupGap : 0) + (regularCount - 1) * kTabInterGap;
    float normalNatural = standalone ? clampf(std::round(content * .365f) + 40.f, 280.f, 540.f)
                                     : pins * 36 + regularCount * compactNaturalTabWidth(content) + gaps;
#if defined(_WIN32) && defined(SAFARIUM_SWIFT_BRIDGE)
    using SwiftTrackWidth = double (__cdecl *)(double, double, int32_t, int32_t, int32_t, int32_t);
    static const auto trackWidth = reinterpret_cast<SwiftTrackWidth>(safarium::swiftBridgeSymbol("safarium_compact_track_width"));
    if (trackWidth) {
        const double result = trackWidth(content, available, normalVisible_, pins, standalone, 0);
        if (result >= 0) normalNatural = float(result);
    }
#endif
    normalTrack_ = computeSpanTrack(normalNatural);
    float distNatural = 428.f;
#if defined(_WIN32) && defined(SAFARIUM_SWIFT_BRIDGE)
    if (trackWidth) {
        const double result = trackWidth(content, available, 1, 0, standalone, 1);
        if (result >= 0) distNatural = float(result);
    }
#endif
    distractionTrack_ = computeSpanTrack(distNatural);

    // CompactTabAddressBar.slotMetrics. Keep the same frames for paint and hit testing.
    float pinWidth = pins ? clampf(std::floor((normalTrack_.w - 120) / pins), 12, 36) : 0;
    const float remaining = std::max(0.f, normalTrack_.w - pins * pinWidth - gaps);
    const int others = regularCount - 1;
    const float equal = std::floor(remaining / regularCount);
    float active = others ? std::min(std::max(equal, remaining - 24 * others),
                                     std::max(equal, compactActiveMinWidth(normalTrack_.w))) : equal;
    float other = others ? std::floor((remaining - active) / others) : 0;
#if defined(_WIN32) && defined(SAFARIUM_SWIFT_BRIDGE)
    using SwiftMetrics = int32_t (__cdecl *)(double, int32_t, int32_t, int32_t, double*);
    static const auto metrics = reinterpret_cast<SwiftMetrics>(safarium::swiftBridgeSymbol("safarium_compact_tab_metrics"));
    double widths[3]{};
    if (metrics && metrics(normalTrack_.w, normalVisible_, pins, 1, widths)) {
        if (pins) pinWidth = float(widths[0]);
        active = float(widths[1]);
        other = float(widths[2]);
    }
#endif
    int remainder = int(remaining - active - others * other);
    normalSlots_.resize(normalVisible_);
    float cursor = normalTrack_.x;
    for (int j = 0; j < normalVisible_; ++j) {
        const int i = normalFirst_ + j;
        float width = pinned(i) ? pinWidth : i == selected ? active : other;
        if (!pinned(i) && i != selected && remainder > 0) { ++width; --remainder; }
        if (j == normalVisible_ - 1) width = normalTrack_.right() - cursor;
        normalSlots_[j] = {cursor, normalTrack_.y, width, normalTrack_.h};
        cursor += width;
        if (j + 1 < normalVisible_ && !pinned(i + 1))
            cursor += pinned(i) ? kTabPinnedGroupGap : kTabInterGap;
    }

    if (distractionControlActive_) {
        visible_ = 1;
        first_ = selected;
        track_ = distractionTrack_;
        slots_ = {distractionTrack_};
    } else {
        visible_ = normalVisible_;
        first_ = normalFirst_;
        track_ = normalTrack_;
        slots_ = normalSlots_;
    }
    if (dragging_) {
        if (down_.i < first_ || down_.i >= first_ + visible_ || int(dragSlots_.size()) != visible_)
            cancel();
        else
            layoutReorderSlots();
    }
    if (closeOffsets_.size() != tabs.size()) departing_ = -1;
    closeOffsets_.assign(tabs.size(), 0);
    auto button = downloadButton();
    auto download = actionHit(CustomToolbarItem::downloads);
    const auto* group = actionGroupFor(download.part);
    if (group && button.w > 0)
        downloads.layout({button.center().x + group->buttons[download.i].opticalOffset.x, 46}, w, h);
    if (menu_.anchored() && menuTrigger_.part == Part::Profile && profile_.frame.w > 1.f) {
        menu_.setPopoverAnchor({std::floor(profile_.frame.center().x), 41.f}, width_, height_);
    }
    if (menu_.anchored() && (menuTrigger_.part == Part::Page || menuTrigger_.part == Part::DistractionBadge || menuTrigger_.part == Part::Translate)) {
        const bool hasIndicator = selected >= 0 && selected < int(tabs.size()) && bool(tabs[selected].pageIndicator);
        const bool hasBadge = !overviewActive && hiddenDistractingItemsCount_ > 0;
        const Rect r = visualTabRect(selected);
        if (r.w > 0) {
            const auto ui = controls(r, false, hasIndicator, hasBadge);
            const float anchorX = menuTrigger_.part == Part::DistractionBadge ? distractionBadgeX(ui, hasIndicator)
                                : menuTrigger_.part == Part::Translate ? translateButtonX(ui, hasIndicator, hasBadge)
                                : ui.page;
            menu_.setPopoverAnchor({std::floor(anchorX), 41}, width_, height_);
        }
    }
}
void BrowserToolbar::setDistractionControlMode(bool active, size_t sessionHiddenCount) {
    distractionHiddenSessionCount_ = active ? sessionHiddenCount : 0;
    if (active == distractionControlActive_) return;
    distractionControlActive_ = active;
    editing_ = false;
    if (active) departing_ = -1;
    addressSlide_.elapsed = 0;
    dismissTabPreview();
    menu_.close();
    cancel();
    if (reducedMotion_) distractionMorph_.snap(active ? 1.f : 0.f);
    else distractionMorph_.target = active ? 1.f : 0.f;
    layout(width_, height_);
}

Rect BrowserToolbar::distractionButtonRect(Rect pill, bool done) const {
    const float right = pill.right() - (done ? 10.f : 36.f);
    return {right - 20.f,pill.center().y - 10.f,20.f,20.f};
}
Rect BrowserToolbar::tabRect(int i) const {
    return i >= first_ && i - first_ < int(slots_.size()) ? slots_[i - first_] : Rect{};
}
int BrowserToolbar::tabAt(Vec2 point) const {
    if (!addressVisible()) return -1;
    if (dragging_ || !dropFromSlots_.empty()) {
        auto covers = [&](int index) {
            const auto r = visualTabRect(index);
            return index >= 0 && index < int(tabs.size()) && r.w > 0 && r.h > 0 && r.contains(point);
        };
        if (dragging_ && covers(down_.i)) return down_.i;
        const int front = reorderLift_.landingWhere(covers, dragging_ ? -1 : selected);
        if (front >= 0) return front;
    }
    for (int i = first_; i < first_ + visible_ && i < int(tabs.size()); ++i) {
        const auto r = visualTabRect(i);
        if (r.w > 0 && r.h > 0 && r.contains(point)) return i;
    }
    return -1;
}

Rect BrowserToolbar::visualTabRect(int index) const {
    const Rect r = reflowTabRect(index);
    if (departing_ >= 0 && previousSlots_.size() == size_t(visible_) &&
        index >= first_ && index < first_ + visible_)
        return transition.interpolate(previousSlots_[index - first_], r, switchTime_);
    return r;
}

Rect BrowserToolbar::reflowTabRect(int index) const {
    if (dragging_ && index >= first_ && index - first_ < int(dragSlots_.size())) {
        if (index == down_.i) return drag_.frame(dragHomeRect_, track_, origin_, mouse_).inset(-2.5f, -3.f);
        const Rect slot = dragSlots_[index - first_];
        if (slot.w > 0) return slot;
    }
    if (externalDropIndex_ >= 0 && index >= first_ && index - first_ < int(externalDropSlots_.size())) {
        const Rect slot = externalDropSlots_[index - first_];
        if (slot.w > 0) return slot;
    }
    Rect end = tabRect(index);
    if (index < 0 || index >= int(dropFromSlots_.size()) || end.w <= 0) return end;
    const Rect start = dropFromSlots_[index];
    if (start.w <= 0) return end;
    const float t = Metrics::tabReflowProgress(dropElapsed_, dropDuration_);
    return {lerpf(start.x,end.x,t), lerpf(start.y,end.y,t),
            lerpf(start.w,end.w,t), lerpf(start.h,end.h,t)};
}

std::vector<Rect> BrowserToolbar::captureVisualTabRects() const {
    if (!detachSlots_.empty() && detachSlots_.size() == tabs.size()) return detachSlots_;
    std::vector<Rect> rects(tabs.size());
    for (int i = 0; i < int(tabs.size()); ++i) rects[i] = visualTabRect(i);
    return rects;
}

void BrowserToolbar::beginDropReflow(std::vector<Rect> fromSlots, int insertedIndex, Rect incomingStart) {
    reorderLift_.reset();
    if (reducedMotion_ || tabs.empty()) {
        dropFromSlots_.clear();
        return;
    }
    if (insertedIndex >= 0 && insertedIndex < int(tabs.size()) && fromSlots.size() + 1 == tabs.size()) {
        dropFromSlots_.resize(tabs.size());
        for (int i = 0; i < int(tabs.size()); ++i) {
            if (i < insertedIndex) dropFromSlots_[i] = fromSlots[i];
            else if (i == insertedIndex) dropFromSlots_[i] = incomingStart.w > 0 ? incomingStart : tabRect(insertedIndex);
            else dropFromSlots_[i] = fromSlots[i - 1];
        }
        // The incoming tab is already selected. Do not also slide the
        // address capsule from the old tab during the cross-window handoff.
        departing_ = -1;
        previousSlots_.clear();
        dropElapsed_ = 0;
        dropDuration_ = safarium::Metrics::kCrossWindowTabDropDuration;
    } else if (fromSlots.size() == tabs.size()) {
        dropFromSlots_ = std::move(fromSlots);
        dropElapsed_ = 0;
        dropDuration_ = Metrics::kTabReflowDuration;
    }
}

void BrowserToolbar::recomputeExternalDropTargets() {
    externalDropTargets_.clear();
    externalDropSlot_ = {};
    if (externalDropIndex_ < 0 || standaloneAddress() || track_.w <= 0 || visible_ <= 0) return;
    const int gapPos = std::clamp(externalDropIndex_ - first_, 0, visible_);
    const int totalVisible = visible_ + 1;
    const float pinWidth = 36.f;
    int pinnedCount = 0;
    for (int j = 0; j < visible_; ++j)
        if (tabs[first_ + j].pinned) ++pinnedCount;
    if (externalDropPinned_) ++pinnedCount;
    const int regularCount = totalVisible - pinnedCount;
    float fixedGaps = 0.f;
    auto isSlotPinned = [&](int pos) {
        if (pos == gapPos) return externalDropPinned_;
        const int orig = pos > gapPos ? pos - 1 : pos;
        return tabs[first_ + orig].pinned;
    };
    for (int pos = 0; pos + 1 < totalVisible; ++pos) {
        if (!isSlotPinned(pos + 1)) fixedGaps += isSlotPinned(pos) ? 4.f : 1.f;
    }
    const float remaining = std::max(0.f, track_.w - pinnedCount * pinWidth - fixedGaps);
    const int activePos = (selected >= first_ && selected < first_ + visible_)
        ? (selected - first_ + (selected - first_ >= gapPos ? 1 : 0))
        : -1;
    const bool activeRegular = activePos >= 0 && !isSlotPinned(activePos);
    const int others = std::max(0, regularCount - (activeRegular ? 1 : 0));
    const float equal = regularCount > 0 ? std::floor(remaining / float(regularCount)) : 0.f;
    const float activeMin = std::min(280.f, std::max(140.f, track_.w * .33f));
    const float activeW = activeRegular
        ? (others ? std::min(std::max(equal, remaining - 24.f * others), std::max(equal, activeMin)) : equal)
        : 0.f;
    const float otherW = others ? std::floor((remaining - activeW) / float(others)) : 0.f;
    int remainder = int(remaining - activeW - others * otherW);
    externalDropTargets_.resize(visible_);
    float cursor = track_.x;
    for (int pos = 0; pos < totalVisible; ++pos) {
        const bool isPin = isSlotPinned(pos);
        float width = isPin ? pinWidth : (pos == activePos ? activeW : otherW);
        if (!isPin && pos != activePos && remainder > 0) { ++width; --remainder; }
        if (pos == totalVisible - 1) width = std::max(0.f, track_.right() - cursor);
        const Rect r{cursor, track_.y, width, track_.h};
        if (pos == gapPos) externalDropSlot_ = r;
        else externalDropTargets_[pos > gapPos ? pos - 1 : pos] = r;
        cursor += width;
        if (pos + 1 < totalVisible && !isSlotPinned(pos + 1))
            cursor += isPin ? 4.f : 1.f;
    }
}

void BrowserToolbar::setExternalDrop(int insertionIndex, bool pinned,
                                     const BrowserTab* ghostTab, Vec2 pointer) {
    if (tabs.empty() || visible_ <= 0) return;
    if (ghostTab) {
        if (standaloneAddress()) externalDropPinned_ = pinned;
        externalDropGhostActive_ = true;
        externalDropGhostTab_ = *ghostTab;
        externalDropPointer_ = pointer;
        if (reducedMotion_) externalDropGhostMorph_ = 1.f;
    }
    // SeparateStrip owns the gap, but shares the incoming tab animation.
    if (standaloneAddress()) return;
    const int clamped = std::clamp(insertionIndex, 0, int(tabs.size()));
    const bool entering = externalDropIndex_ < 0;
    if (!entering && externalDropIndex_ == clamped && externalDropPinned_ == pinned) return;
    if (entering || externalDropSlots_.size() != size_t(visible_)) {
        externalDropSlots_.resize(visible_);
        for (int j = 0; j < visible_; ++j) externalDropSlots_[j] = visualTabRect(first_ + j);
        departing_ = -1;
        reorderLift_.reset();
    }
    externalDropIndex_ = clamped;
    externalDropPinned_ = pinned;
    dropFromSlots_.clear();
    recomputeExternalDropTargets();
    if (reducedMotion_ && externalDropTargets_.size() == size_t(visible_))
        externalDropSlots_ = externalDropTargets_;
}

void BrowserToolbar::clearExternalDrop(bool animateClose) {
    externalDropGhostActive_ = false;
    externalDropGhostMorph_ = 0.f;
    externalDropGhostTab_ = {};
    if (externalDropIndex_ < 0) return;
    if (animateClose && !reducedMotion_ && externalDropSlots_.size() == size_t(visible_)) {
        dropFromSlots_.assign(tabs.size(), {});
        for (int j = 0; j < visible_; ++j) dropFromSlots_[first_ + j] = externalDropSlots_[j];
        dropElapsed_ = 0;
        dropDuration_ = Metrics::kTabReflowDuration;
    }
    externalDropIndex_ = -1;
    externalDropPinned_ = false;
    externalDropSlot_ = {};
    externalDropSlots_.clear();
    externalDropTargets_.clear();
}

void BrowserToolbar::setExternalDropHidden(bool hidden) {
    externalDropHidden_ = hidden;
    if (reducedMotion_) externalDropHideMorph_ = hidden ? 1.f : 0.f;
}

Rect BrowserToolbar::externalDropSlotRect() const {
    return externalDropIndex_ >= 0 ? externalDropSlot_ : Rect{};
}

Rect BrowserToolbar::detachedPreviewAt(Vec2 pointer) const {
    if (detachedPreviewRelative_.w <= 0.f || detachedPreviewRelative_.h <= 0.f) return {};
    auto rect = detachedPreviewRelative_;
    rect.x += pointer.x;
    rect.y += pointer.y;
    return rect;
}
bool BrowserToolbar::hasTranslateButton(Rect r, bool editor) const {
    if (editor || overviewActive || distractionControlActive_) return false;
    // Reserve the slot for every frame in which the glyph can be drawn,
    // including the fade after a navigation resets language detection.
    if (!(translateAvailable_ || translateActive_) && translateReveal_.value() <= .01f) return false;
    if (selected < 0 || selected >= int(tabs.size())) return false;
    const auto& tab = tabs[selected];
    if (tab.readerActive || tab.address.empty() || tab.address.starts_with("safarium://")) return false;
    return r.w >= (standaloneAddress() ? 160.f : 150.f);
}

float BrowserToolbar::translateButtonX(const TabControls& ui, bool hasIndicator, bool hasDistractionBadge) const {
    if (standaloneAddress()) {
        return ui.reload - 22.f;
    }
    const int slots = 1 + (hasIndicator ? 1 : 0) + (hasDistractionBadge ? 1 : 0);
    return ui.page - 24.f * float(slots);
}

Rect BrowserToolbar::translateButtonRect() const {
    if (!addressVisible() || selected < 0 || selected >= int(tabs.size())) return {};
    const Rect r = visualTabRect(selected);
    const bool editor = active_ && editing_;
    if (!hasTranslateButton(r, editor)) return {};
    const bool hasIndicator = bool(tabs[selected].pageIndicator);
    const bool hasBadge = !overviewActive && hiddenDistractingItemsCount_ > 0;
    const auto ui = controls(r, false, hasIndicator, hasBadge);
    const float tx = translateButtonX(ui, hasIndicator, hasBadge);
    return {tx - 10.f, 15.f, 20.f, 22.f};
}

TabControls BrowserToolbar::controls(Rect r, bool editor, bool hasIndicator, bool hasDistractionBadge) const {
    const bool activeReader = !editor && !overviewActive && selected >= 0 && selected < int(tabs.size()) &&
                              tabs[selected].readerActive;
    const bool hasTranslate = hasTranslateButton(r, editor);
    if (standaloneAddress()) {
        const float page = r.x + 20;
        if (activeReader)
            return {-100, -100, page + 24.f, page, page + 20.f, r.right() - 12.f, false};
        const float reload = r.right() - 20;
        return {-100, reload, page + 24, page, r.x + 54, reload - (hasTranslate ? 42.f : 18.f), false};
    }
    const bool hasRightAccessory = (hasIndicator || hasDistractionBadge || hasTranslate) && !editor;
    auto result = tabControls(r, hasRightAccessory,
                              selected > first_ && selected + 1 < first_ + visible_, editor, hasRightAccessory);
    if (activeReader) {
        result.page = r.right() - 18.f;
        result.reload = -100.f;
        result.indicator = result.page - 26.f;
        result.trailing = r.right() - 38.f;
        result.disclosure = true;
        return result;
    }
    // Keep Reload one button pitch from its nearest visible neighbor, including
    // when a compact tab crosses the wide-label breakpoint.
    constexpr float reloadPitch = 22.f;
    if (!hasRightAccessory || (!result.disclosure && !hasDistractionBadge && !hasTranslate)) {
        result.page = r.right() - 20.f;
        result.reload = result.page - reloadPitch;
        result.trailing = result.reload - 9.f;
    } else if (hasDistractionBadge || hasTranslate) {
        result.page = r.right() - 22.f;
        result.indicator = result.page - 24.f;
        const float leftmostAccessory = hasTranslate
            ? translateButtonX(result, hasIndicator, hasDistractionBadge)
            : distractionBadgeX(result, hasIndicator);
        result.reload = leftmostAccessory - reloadPitch;
        result.trailing = result.reload - 9.f;
        result.disclosure = true;
    }
    return result;
}
float BrowserToolbar::distractionBadgeX(const TabControls& ui, bool hasIndicator) const {
    return ui.page + (standaloneAddress() ? 24.f : -24.f) * (hasIndicator ? 2.f : 1.f);
}
static std::string editableAddress(const std::string &url);
BrowserToolbar::Hit BrowserToolbar::hit(Vec2 p) const {
    int i = hitTestTrafficLights(p, lights.offsetX, lights.offsetY, &lights);
    if (i >= 0) return {Part::Light, i};
    if ((i = side_.hit(p)) >= 0) return {Part::Side, i};
    if ((i = profile_.hit(p)) >= 0) return {Part::Profile, i};
    if ((i = nav_.hit(p)) >= 0) return {Part::Nav, i};
    if ((i = extensions.hit(p)) >= 0) return {Part::Extension, i};
    if ((i = leftTools_.hit(p)) >= 0) return {Part::LeftTools, i};
    if ((i = tools_.hit(p)) >= 0) return {Part::Tools, i};
    if ((i = privacy_.hit(p)) >= 0) return {Part::Privacy, i};
    if (!addressVisible()) return {};
    if (int j = tabAt(p); j >= 0) {
        auto r = visualTabRect(j);
        if (distractionControlActive_ && j == selected) {
            const auto pill = r.inset(standaloneAddress() ? 0.f : 3.f);
            if (distractionButtonRect(pill,false).contains(p)) return {Part::DistractionCancel,j};
            if (distractionButtonRect(pill,true).contains(p)) return {Part::DistractionDone,j};
            return {Part::DistractionStatus,j};
        }

        const bool editor = active_ && editing_ && j == selected;
        const bool badge = j == selected && !editor && !overviewActive && hiddenDistractingItemsCount_ > 0;
        auto ui = controls(r, editor, bool(tabs[j].pageIndicator),badge);
        if (!editor && closeOffsets_[j] > 0) ui.close = r.x + closeOffsets_[j];
        if (!standaloneAddress() && !overviewActive && tabs.size() > 1 && !tabs[j].pinned &&
            (j == selected || r.w >= compactTabLabelMinWidth) &&
            std::abs(p.x - ui.close) < 9 && std::abs(p.y - 26) < 10)
            return {Part::Close, j};
        const bool typedAway = editor && (!addressCompletion.suffix.empty() || bool(addressCompletion.iconOverride) ||
                                          !addressCompletion.symbolOverride.empty() || edit_.text != editableAddressForTab(tabs[j]));
        const bool webAddress = !overviewActive && !tabs[j].address.empty() && !tabs[j].address.starts_with("safarium://") && !typedAway;
        if (j == selected && std::abs(p.y - 26) <= 11) {
            const bool indicator = !editor && bool(tabs[j].pageIndicator) && (ui.disclosure || standaloneAddress() || r.w >= 112.f);
            const bool translate = webAddress && hasTranslateButton(r, editor);
            if (translate && std::abs(p.x - translateButtonX(ui, indicator, badge)) <= 10)
                return {Part::Translate, j};
            if (webAddress && badge && std::abs(p.x - distractionBadgeX(ui,indicator)) <= 9)
                return {Part::DistractionBadge,j};
            if (webAddress && indicator && std::abs(p.x - ui.indicator) <= 10)
                return {Part::Audio, j};
            if (webAddress && !editor && tabs[j].readerActive &&
                (standaloneAddress() ? p.x <= r.x + 36.f : p.x >= r.right() - 36.f))
                return {Part::Page, j};
            if (webAddress && std::abs(p.x - ui.page) <= 11)
                return {Part::Page, j};
            if (!tabs[j].readerActive &&
                (webAddress || (!overviewActive && standaloneAddress() && pageLoading)) && std::abs(p.x - ui.reload) <= 10)
                return {Part::Reload, j};
        }
        if (!standaloneAddress() && !overviewActive && j != selected && bool(tabs[j].pageIndicator) &&
            r.w >= 54 && std::abs(p.x - (r.right() - 15.f)) <= 10 && std::abs(p.y - 26) <= 10)
            return {Part::Audio, j};
        if (editor) return {Part::Editor, j};
        return {Part::Tab, j};
    }
    return {};
}
std::optional<CustomToolbarItem> BrowserToolbar::customizableItemAt(Vec2 point) const {
    if (!customization) return {};
    if (side_.frame.w > 0 && side_.frame.contains(point)) return CustomToolbarItem::sidebar;
    if (nav_.frame.w > 0 && nav_.frame.contains(point)) return CustomToolbarItem::backForward;
    if (privacy_.frame.w > 0 && privacy_.frame.contains(point)) return CustomToolbarItem::privacyReport;
    for (Part part : {Part::LeftTools, Part::Tools}) {
        const auto* group = actionGroupFor(part);
        for (int i = 0; i < int(group->buttons.size()); ++i) {
            if (group->cell(i).w > 0 && group->cell(i).contains(point)) return actionItem({part, i});
        }
    }
    for (const auto& [item, frame] : spacerFrames_)
        if (frame.w > 0 && frame.contains(point)) return item;
    if (addressVisible() && track_.contains(point)) return CustomToolbarItem::addressBar;
    return {};
}

ToolbarGroup BrowserToolbar::customizationButton(CustomToolbarItem item) const {
    ToolbarGroup lifted;
    if (item == CustomToolbarItem::sidebar || item == CustomToolbarItem::backForward) {
        const auto& group = item == CustomToolbarItem::sidebar ? side_ : nav_;
        lifted.frame = group.frame;
        lifted.buttons = group.buttons;
        lifted.separators = group.separators;
        lifted.leadingWidth_ = group.leadingWidth_;
        lifted.singleAction_ = group.singleAction_;
        lifted.glassStyle = group.glassStyle;
    } else if (auto hit = actionHit(item); auto group = actionGroupFor(hit.part)) {
        lifted.frame = group->cell(hit.i);
        lifted.buttons = {group->buttons[hit.i]};
        lifted.glassStyle = group->glassStyle;
    }
    return lifted;
}

Rect BrowserToolbar::landCustomizationButton(CustomToolbarItem item, float opacity) {
    if (item == CustomToolbarItem::addressBar) return track_;
    if (item == CustomToolbarItem::sidebar || item == CustomToolbarItem::backForward) {
        auto& group = item == CustomToolbarItem::sidebar ? side_ : nav_;
        for (auto& button : group.buttons) button.landingOpacity = opacity;
        return group.frame;
    }
    const auto hit = actionHit(item);
    if (hit.i < 0) return {};
    auto& group = hit.part == Part::LeftTools ? leftTools_ : hit.part == Part::Privacy ? privacy_ : tools_;
    if (hit.i >= int(group.buttons.size())) return {};
    auto& button = group.buttons[hit.i];
    button.landingOpacity = opacity;
    button.movement = {};
    return group.cell(hit.i);
}

void BrowserToolbar::moveSpacer(Vec2 source, std::optional<Vec2> destination) {
    if (!customization) return;
    for (size_t i = 0; i < spacerFrames_.size(); ++i) {
        if (!spacerFrames_[i].second.contains(source)) continue;
        const float mid = addressVisible() ? track_.center().x : width_ * .5f;
        std::optional<ToolbarSide> side;
        if (destination) side = destination->x < mid ? ToolbarSide::left : ToolbarSide::right;
        customization->moveSpacer(i, side);
        return;
    }
}

void BrowserToolbar::previewCustomItem(std::optional<ToolbarItem> item, std::optional<Vec2> destination) {
    draggedItem = item;
    preview_.reset();
    if (!customization || !item || *item == ToolbarItem::addressBar || isSpacer(*item)) return;
    // A shield can occupy its own group or a cell in either action capsule.
    // Use the drop rules on a detached layout, leaving the saved toolbar untouched.
    preview_ = customization->previewCopy();
    if (destination) applyCustomItem(*preview_, *item, *destination);
    else preview_->setVisible(false, *item);
}

void BrowserToolbar::applyCustomItem(ToolbarCustomizationStore& model, ToolbarItem item, Vec2 point) const {
    const float mid = addressVisible() ? track_.center().x : width_ * .5f;
    const ToolbarSide side = point.x < mid ? ToolbarSide::left : ToolbarSide::right;
    if (item == CustomToolbarItem::addressBar) {
        std::set<CustomToolbarItem> toRight(model.rightClusters.begin(), model.rightClusters.end());
        for (auto cluster : {CustomToolbarItem::sidebar, CustomToolbarItem::backForward, CustomToolbarItem::privacyReport}) {
            const auto frame = clusterFrame(cluster);
            if (frame.w <= 0) continue;
            if (frame.center().x > point.x) toRight.insert(cluster);
            else toRight.erase(cluster);
        }
        model.setVisible(true, item);
        model.splitClusters(toRight);
    } else {
        const bool overActions = (leftTools_.frame.w > 0 && leftTools_.frame.inset(-6, -12).contains(point)) ||
                                 (tools_.frame.w > 0 && tools_.frame.inset(-6, -12).contains(point));
        if (item == CustomToolbarItem::sidebar || item == CustomToolbarItem::backForward ||
            (item == CustomToolbarItem::privacyReport && !overActions)) {
            const auto& clusters = side == ToolbarSide::left ? model.leftClusters : model.rightClusters;
            int index = 0, count = 0;
            for (auto other : clusters) {
                if (other == item) continue;
                const auto frame = clusterFrame(other);
                if (frame.w > 0 && frame.center().x < point.x) index = count + 1;
                ++count;
            }
            model.setVisible(true, item);
            model.placeCluster(item, side, index);
        } else if (safarium::isMovableAction(item)) {
            const auto& items = side == ToolbarSide::left ? model.leftActionOrder : model.rightActionOrder;
            int index = 0, count = 0;
            for (auto other : items) {
                if (other == item) continue;
                const auto hit = actionHit(other);
                const auto* group = actionGroupFor(hit.part);
                if (group && group->cell(hit.i).center().x < point.x) index = count + 1;
                ++count;
            }
            model.placeAction(item, side, index);
        } else if (safarium::isSpacer(item)) {
            model.addSpacer(item, side);
        }
    }
}

void BrowserToolbar::placeCustomItem(CustomToolbarItem item, Vec2 point) {
    if (!customization) return;
    applyCustomItem(*customization, item, point);
    preview_.reset();
    cancel();
    menu_.close();
    layout(width_, height_);
}

bool BrowserToolbar::isEmptyTitlebar(float x, float y) const {
    return y < 52 && !editing_ && !menu_.isOpen() && !downloads.isOpen() && hit({x, y}).part == Part::Empty &&
           !profile_.frame.contains({x, y}) && !tools_.frame.contains({x, y}) && !leftTools_.frame.contains({x, y}) &&
           !privacy_.frame.contains({x, y}) && !nav_.frame.contains({x, y});
}
void BrowserToolbar::send(Action a, int i) {
    if (onAction) onAction(a, i);
}
void BrowserToolbar::cancel() {
    down_ = {};
    pendingTextDrag_ = false;
    pagePressConsumed_ = false;
    gesture_ = SelectionGesture::None;
    dragging_ = false;
    standaloneDragCancelled_ = false;
    drag_ = {};
    externalDropHidden_ = false;
    externalDropHideMorph_ = 0.f;
    dragSlots_.clear();
    reorderSlots_.clear();
    dragStartWidths_.clear();
    dragVelocities_.clear();
    dragPreHome_ = {};
    dragTargetHome_ = {};
    dragHomeRect_ = {};
    dragMorphElapsed_ = 0.f;
    dragDepartingTab_ = -1;
    dragEdgeScrollAccum_ = 0.f;
    dragTrack_ = {};
    target_ = -1;
    hold_ = 0;
    edit_.handleMouseUp();
}
Rect BrowserToolbar::selectionRect() const {
    // The pill has its own origin. Interpolate it only once, like each slot.
    Rect pill = reflowTabRect(selected).inset(standaloneAddress() ? 0.f : 3.f);
    if (departing_ < 0) return pill;
    return transition.interpolate(previousPill_, pill, switchTime_);
}
void BrowserToolbar::beginSwitch(int i) {
    if (selected == i) return;
    cancelPagePress();
    dismissTabPreview();
    previousPill_ = selectionRect();
    std::vector<Rect> liveSlots;
    if (!reducedMotion_ && !standaloneAddress() && visible_ > 1 && selected >= first_ && selected < first_ + visible_ && i >= first_ &&
        i < first_ + visible_ && closeOffsets_.size() == tabs.size()) {
        liveSlots.resize(visible_);
        for (int j = 0; j < visible_; ++j) liveSlots[j] = visualTabRect(first_ + j);
        previousSlots_ = std::move(liveSlots);
        departing_ = selected;
        switchTime_ = 0;
    } else {
        departing_ = -1;
    }
    addressSlide_.elapsed = 0;
    selected = i;
    actionsVisible_ = false;
    hoveredTab_ = -1;
}
void BrowserToolbar::setReducedMotion(bool reduced) {
    reducedMotion_ = reduced;
    if (!reduced) return;
    reorderLift_.reset();
    dropFromSlots_.clear();
    loadProgressWidth_.snap(loadProgressTarget_);
    loadProgressOpacity_.snap(loadProgressVisible_ ? 1.f : 0.f);
    distractionMorph_.snap(distractionControlActive_ ? 1.f : 0.f);
    departing_ = -1;
    addressSlide_.elapsed = editing_ ? AddressSlide::duration : 0.f;
    if (previewTab_ >= 0) previewFrame_ = tabPreviewTarget(previewTab_);
    previewGlide_ = .15f;
}
void BrowserToolbar::select(int i) {
    if (i < 0 || i >= int(tabs.size())) return;
    if (dragging_) cancel();
    clearSelection();
    beginSwitch(i);
    editing_ = false;
    layout(width_, height_);
    send(Action::Select, i);
}
static std::string editableAddress(const std::string &url) {
    if (url.starts_with("safarium://")) return {};
    auto scheme = url.find("://");
    if (scheme != std::string::npos && url.ends_with('/') &&
        url.find_first_of("/?#", scheme + 3) == url.size() - 1)
        return url.substr(0, url.size() - 1);
    return url;
}
std::string BrowserToolbar::editableAddressForTab(const BrowserTab &tab) const {
    if (auto query = reflectedSearchQuery(tab); !query.empty()) return query;
    return editableAddress(tab.address);
}
float BrowserToolbar::addressProgress() const {
    if (!active_) return 0.f;
    if (reducedMotion_) return editing_ ? 1.f : 0.f;
    const float p = addressSlide_.progress();
    return p * p * (3.f - 2.f * p);
}

bool BrowserToolbar::showAddressEditor(const BrowserTab &tab) const {
    if (!active_) return false;
    if (editing_) return true;
    // Keep the outgoing URL visible, but never bring back a discarded draft.
    return addressProgress() > 0 && !overviewActive && !edit_.empty() &&
           edit_.text == editableAddressForTab(tab);
}

void BrowserToolbar::drawAddressEditor(const ElementContext &c, DrawList &out, Renderer &renderer,
                                       Rect field, const std::string &label) {
    const float p = addressProgress();
    const auto &url = edit_.text;
    if (p < 1 && !label.empty() && !url.empty() && addressCompletion.suffix.empty() &&
        url == editableAddressForTab(tabs[selected]) && (!editing_ || (edit_.caret == 0 && edit_.selAnchor == url.size()))) {
        // Make room for the complete scheme before fading it in. The hostname
        // reaches its position in the editable URL before the two runs overlap.
        const auto scheme = url.find("://");
        size_t prefix = 0;
        if (!showFullWebsiteAddress && scheme != std::string::npos) {
            prefix = scheme + 3;
            const auto end = url.find_first_of("/?#", prefix);
            const auto user = url.rfind('@', end);
            if (user != std::string::npos && user >= prefix) prefix = user + 1;
            if (url.compare(prefix, 4, "www.") == 0) prefix += 4;
        }
        const float scale = c.custom ? clampf(c.custom->theme.fontScale, .5f, 2.5f) : 1.f;
        const float prefixWidth = renderer.measureTextWidth(url.substr(0, prefix), 13 * scale, regular);
        const float x = field.x - 2.f;
        constexpr float aligned = .6f;
        const float reveal = std::max(0.f, (p - aligned) / (1.f - aligned));
        const float hostX = x + prefixWidth * std::min(1.f, p / aligned);
        const float origin = hostX - prefixWidth;
        const float labelEnd = hostX + renderer.measureTextWidth(label, 13 * scale, regular) + 2.f;
        const float left = lerpf(x, field.x, p);
        const float right = lerpf(std::min(labelEnd, field.right()), field.right(), p);
        const Vec4 clip{left, field.center().y - 8, std::max(1.f, right - left), 16};
        auto selection = addressSelectionColor.value_or(c.darkMode ? Vec4::hex(0x2e587d) : Vec4::hex(0xb4d7ff));
        selection.w *= p;
        field.y -= .5f;
        const auto first = out.texts.size();
        drawEditableTextContent(c, out, renderer, makeThemeColors(c.darkMode), field, edit_, {},
                                c.windowActive && edit_.hasSelection(), origin, 13, regular,
                                toolbarInk(c, reveal), {}, clip, 1, false, &selection);
        putTextCmd(c, out, label, hostX, field.center().y, 13, regular,
                   toolbarInk(c, (c.darkMode ? .90f : .715f) * (1.f - reveal)), 0, 1,
                   {left, clip.y, std::max(1.f, field.right() - left), clip.w});
        for (size_t i = first; i < out.texts.size(); ++i) out.texts[i].snapToPixels = false;
        return;
    }
    const auto first = out.texts.size();
    const auto prompt = edit_.empty() ? fitToolbarLabel(renderer, addressPrompt, field.w) : std::string{};
    if (allowNativeCaret && editing_ && c.windowActive && edit_.canEdit() && !edit_.hasSelection() &&
        (addressCompletion.suffix.empty() || edit_.text.empty())) {
        const float start = field.x, end = field.right(), cy = field.center().y, titleX = start - 2.f;
        const Vec4 clip{start, cy - 8.f, std::max(1.f, end - start), 16.f};
        const Vec4 selection = addressSelectionColor.value_or(c.darkMode ? Vec4::hex(0x345b94) : Vec4::hex(0xb4d7ff));
        auto theme = makeThemeColors(c.darkMode);
        const Vec4 caretCol = toolbarInk(c, .92f);
        theme.accentBlue = caretCol;
        Rect textRow = field;
        textRow.y -= .5f;
        const Vec4 transparentCaret{0.f, 0.f, 0.f, 0.f};
        drawEditableTextContent(c, out, renderer, theme, textRow, edit_, prompt, c.windowActive, titleX, 13,
                                FontWeight::Regular, toolbarInk(c, 1), toolbarInk(c, .52f), clip, 1, false,
                                &selection, &transparentCaret);
        const float caretH = clampf(textRow.h - 12.0f, 13.0f, 18.0f);
        const float drawX = edit_.lastTextOriginX - edit_.scrollX;
        const float caretX = clampf(drawX + edit_.xAtByte(edit_.caret), clip.x, clip.x + clip.z - 2.0f);
        nativeCaret_.visible = true;
        nativeCaret_.x = caretX;
        nativeCaret_.y = textRow.center().y - caretH * 0.5f;
        nativeCaret_.w = 2.0f;
        nativeCaret_.h = caretH;
        nativeCaret_.clipX = clip.x;
        nativeCaret_.clipY = clip.y;
        nativeCaret_.clipW = clip.z;
        nativeCaret_.clipH = clip.w;
        nativeCaret_.r = caretCol.x;
        nativeCaret_.g = caretCol.y;
        nativeCaret_.b = caretCol.z;
        nativeCaret_.a = caretCol.w;
        nativeCaret_.editStamp = edit_.lastEditTime;
    } else {
        drawAddressText(c, out, renderer, field, edit_, prompt,
                        addressSelectionColor, addressCompletion.suffix, addressCompletion.suffixSelected);
    }
    if (edit_.empty()) styleAddressPrompt(renderer, out, first);
}

void BrowserToolbar::setAddressCompletion(std::string fullText, size_t selectFromByte,
                                          std::string suffix, bool suffixSelected,
                                          ToolbarArtwork iconOverride, std::string symbolOverride) {
    edit_.text = std::move(fullText);
    const size_t selStart = std::min(selectFromByte, edit_.text.size());
    edit_.selAnchor = selStart;
    edit_.caret = edit_.text.size();
    if (selStart == 0) edit_.scrollX = 0.f;
    if (!suffixSelected && selStart == edit_.text.size()) edit_.lastEditTime = time_;
    addressCompletion = {std::move(suffix), suffixSelected, std::move(iconOverride), std::move(symbolOverride)};
}

void BrowserToolbar::setAddressVisualHint(std::string suffix,
                                          ToolbarArtwork iconOverride,
                                          std::string symbolOverride) {
    addressCompletion = {std::move(suffix), false, std::move(iconOverride), std::move(symbolOverride)};
}

void BrowserToolbar::scrollAddressRowIntoView(float rowTop, float rowBottom) {
    const Rect panel = addressPanel();
    if (panel.h <= 0.f || addressPanelHeight <= panel.h) return;
    const float maxScroll = std::max(0.f, addressPanelHeight - panel.h);
    float scrollY = std::clamp(addressScroll_.estimatedScrollY(), 0.f, maxScroll);
    if (rowTop - 6.f < scrollY) scrollY = std::max(0.f, rowTop - 6.f);
    else if (rowBottom + 6.f > scrollY + panel.h) scrollY = std::min(maxScroll, rowBottom + 6.f - panel.h);
    else return;
    addressScroll_.updateMetrics({.scrollY = scrollY,
                                  .contentHeight = addressPanelHeight,
                                  .viewportHeight = panel.h,
                                  .synchronousPosition = true}, true, time_);
}

bool BrowserToolbar::acceptsAddressText(Vec2 point) const {
    if (overviewActive || distractionControlActive_ || selected < 0 || selected >= int(tabs.size())) return false;
    return tabAt(point) == selected;
}

bool BrowserToolbar::dropAddressText(Vec2 point, const std::string& text, bool local, bool copy) {
    if (!acceptsAddressText(point) || text.empty()) return false;
    if (!editing_) focusAddress();
    if (!editing_) return false;
    const auto first = edit_.selMin(), last = edit_.selMax();
    const auto at = std::min(edit_.text.size(), edit_.byteAtLocalX(point.x - edit_.lastTextOriginX + edit_.scrollX));
    if (local && edit_.hasSelection() && edit_.selectedText() == text) {
        if (!copy && at >= first && at <= last) return false;
        // Replace a single range so Undo restores the original selection.
        if (copy) {
            if (!edit_.replaceRange(at, at, text, time_)) return false;
        } else if (at < first) {
            if (!edit_.replaceRange(at, last, text + edit_.text.substr(at, first - at), time_)) return false;
        } else {
            if (!edit_.replaceRange(first, at, edit_.text.substr(last, at - last) + text, time_)) return false;
        }
        edit_.selAnchor = at < first || copy ? at : at - text.size();
        edit_.caret = edit_.selAnchor + text.size();
    } else if (first == last) {
        if (!edit_.replaceRange(at, at, text, time_)) return false;
    } else if (!edit_.replaceRange(first, last, text, time_)) return false;
    addressCompletion = {};
    if (onAddressEdited) onAddressEdited(edit_.text);
    return true;
}

void BrowserToolbar::focusAddress() {
    if (!addressVisible() || distractionControlActive_) return;
    clearReaderAvailableHint();
    dismissTabPreview();
    clearSelection();
    departing_ = -1;
    addressCompletion = {};
    if (!editing_) {
        edit_ = TextEditState(overviewActive ? std::string{} : editableAddressForTab(tabs[selected]));
        resetAddressScroll();
        if (onAddressEdited) onAddressEdited({});
    }
    editing_ = true;
    edit_.selectAll(time_);
    // Show the beginning of a long address on first focus.
    std::swap(edit_.selAnchor, edit_.caret);
}
void BrowserToolbar::newTab() {
    const int previousTab = selected;
    tabs.push_back({"Start Page", {}, {}});
    select(int(tabs.size()) - 1);
    focusAddress();
    send(Action::NewTab, previousTab);
}
void BrowserToolbar::closeTab(int i) {
    if (i < 0 || i >= int(tabs.size())) return;
    if (selected == i) {
        editing_ = false;
        addressSlide_.elapsed = 0;
    }
    departing_ = -1;
    send(Action::Close, i);
}

void BrowserToolbar::clearSelection() {
    selection_.clear();
    anchor_ = -1;
}

void BrowserToolbar::modifyTabSelection(int index, bool range) {
    if (index < 0 || index >= int(tabs.size())) return;
    dismissTabPreview();
    modifySelection(index, range);
}

void BrowserToolbar::openTabContextMenu(int index, Vec2 point) {
    if (index < 0 || index >= int(tabs.size())) return;
    dismissTabPreview();
    cancel();
    mouse_ = point;
    context({Part::Tab, index});
}

void BrowserToolbar::modifySelection(int index, bool range) {
    if (tabs.size() < 2) return;
    editing_ = false;
    if (range) {
        if (anchor_ < 0) anchor_ = selected;
        selection_.clear();
        for (int i = std::min(anchor_, index); i <= std::max(anchor_, index); ++i)
            selection_.insert(i);
    } else {
        if (selection_.empty()) selection_.insert(selected);
        if (selection_.erase(index)) {
            if (index == selected && !selection_.empty()) {
                beginSwitch(*selection_.begin());
                layout(width_, height_);
                send(Action::Select, selected);
            }
        } else {
            selection_.insert(index);
            anchor_ = index;
        }
    }
    if (selection_.size() <= 1) clearSelection();
}

void BrowserToolbar::eraseTab(int index) {
    if (index < 0 || index >= int(tabs.size())) return;
    dismissTabPreview();
    cancel();
    departing_ = -1;
    tabs.erase(tabs.begin() + index);
    if (index < selected) --selected;
    selected = std::min(selected, int(tabs.size()) - 1);
    if (index == anchor_) anchor_ = -1;
    else if (index < anchor_) --anchor_;
    std::set<int> remaining;
    for (int i : selection_) if (i != index) remaining.insert(i - (i > index));
    selection_ = std::move(remaining);
    if (selection_.size() <= 1) clearSelection();
}

// Snapshot the strip before callbacks start removing tabs and changing focus.
void BrowserToolbar::closeIndices(std::vector<int> indices) {
    clearSelection();
    for (auto i = indices.rbegin(); i != indices.rend(); ++i) closeTab(*i);
}

void BrowserToolbar::closeSelection() {
    if (selection_.empty()) closeTab(selected);
    else closeIndices(std::vector<int>(selection_.begin(), selection_.end()));
}

void BrowserToolbar::closeTabsAround(int index, CloseRange range) {
    if (index < 0 || index >= int(tabs.size())) return;
    std::vector<int> closing;
    for (int i = 0; i < int(tabs.size()); ++i) {
        if (tabs[i].pinned || i == index) continue;
        if ((i < index && range != CloseRange::Right) || (i > index && range != CloseRange::Left))
            closing.push_back(i);
    }
    closeIndices(std::move(closing));
}

void BrowserToolbar::togglePin(int index) {
    if (index < 0 || index >= int(tabs.size())) return;
    auto& tab = tabs[index];
    if (!tab.pinned && !tab.isWebPage()) return;
    tab.pinned = !tab.pinned;
    int pins = std::count_if(tabs.begin(), tabs.end(), [](const auto& t) { return t.pinned; });
    int to = pins - int(tab.pinned);
    if (pins == int(tabs.size())) tabs.push_back({"Start Page", {}});
    moveTab(index, to);
    layout(width_, height_);
    send(Action::Pin, to);
}

void BrowserToolbar::togglePinnedSelection() {
    if (selection_.empty()) return;
    bool pin = !std::all_of(selection_.begin(), selection_.end(), [&](int i) { return tabs[i].pinned; });
    for (int i : selection_)
        if (!pin || tabs[i].isWebPage()) tabs[i].pinned = pin;
    std::vector<int> order(tabs.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_partition(order.begin(), order.end(), [&](int i) { return tabs[i].pinned; });
    applyOrder(order);
    send(Action::Pin, selected);
}

static std::string tabHost(const std::string& url) {
    const auto scheme = url.find("://");
    if (scheme == std::string::npos || url.starts_with("safarium://")) return {};
    auto start = scheme + 3;
    auto host = url.substr(start, url.find_first_of("/?#", start) - start);
    if (auto user = host.rfind('@'); user != std::string::npos) host.erase(0, user + 1);
    if (auto port = host.rfind(':');
        port != std::string::npos && (host.front() != '[' || host.find(']') < port))
        host.resize(port);
    return host;
}

static bool isGoogleSearchHost(std::string_view host) {
    if (host == "google.com") return true;
    if (!host.starts_with("google.")) return false;
    host.remove_prefix(7);
    if (host.starts_with("co.")) host.remove_prefix(3);
    else if (host.starts_with("com.")) host.remove_prefix(4);
    return host.size() == 2 && host.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string_view::npos;
}

static std::string decodeSearchParam(std::string_view raw) {
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '+') {
            out.push_back(' ');
        } else if (raw[i] == '%' && i + 2 < raw.size()) {
            const int hi = hexVal(raw[i + 1]);
            const int lo = hexVal(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(raw[i]);
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

std::string BrowserToolbar::reflectedSearchQuery(const BrowserTab& tab) const {
    if (showFullWebsiteAddress || tab.address.empty()) return {};
    const std::string_view url = tab.address;
    const size_t schemePos = url.find("://");
    if (schemePos == std::string_view::npos) return {};
    std::string scheme(url.substr(0, schemePos));
    for (auto& ch : scheme) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (scheme != "http" && scheme != "https") return {};

    auto host = tabHost(tab.address);
    for (auto& ch : host) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (host.starts_with("www.")) host.erase(0, 4);
    if (host.empty()) return {};

    const size_t afterScheme = schemePos + 3;
    const size_t pathStart = url.find('/', afterScheme);
    const size_t queryStart = url.find('?', afterScheme);
    const size_t fragStart = url.find('#', afterScheme);
    if (queryStart == std::string_view::npos || (fragStart != std::string_view::npos && queryStart > fragStart))
        return {};
    std::string path;
    if (pathStart != std::string_view::npos && pathStart < queryStart) {
        path = std::string(url.substr(pathStart, queryStart - pathStart));
        for (auto& ch : path) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    }

    std::string_view paramName;
    switch (searchEngine) {
        case SearchEngineId::Google:
            if (isGoogleSearchHost(host) && (path == "/search" || path == "/search/")) paramName = "q";
            break;
        case SearchEngineId::DuckDuckGo:
            if (host == "duckduckgo.com" && (path.empty() || path == "/")) paramName = "q";
            break;
        case SearchEngineId::Bing:
            if (host == "bing.com" && (path == "/search" || path == "/search/" ||
                                       path == "/images/search" || path == "/images/search/" ||
                                       path == "/news/search" || path == "/news/search/" ||
                                       path == "/videos/search" || path == "/videos/search/"))
                paramName = "q";
            break;
        case SearchEngineId::Yahoo:
            if (host == "search.yahoo.com" && (path == "/search" || path.starts_with("/search/")))
                paramName = "p";
            break;
        case SearchEngineId::Ecosia:
            if (host == "ecosia.org" && (path == "/search" || path.starts_with("/search/"))) paramName = "q";
            break;
        case SearchEngineId::Perplexity:
            if (host == "perplexity.ai" && (path == "/search" || path.starts_with("/search/"))) paramName = "q";
            break;
        case SearchEngineId::Kagi:
            if (host == "kagi.com" && (path == "/search" || path.starts_with("/search/"))) paramName = "q";
            break;
        case SearchEngineId::Startpage:
            if (host == "startpage.com" && (path == "/do/search" || path == "/do/search/")) paramName = "q";
            break;
        case SearchEngineId::Brave:
            if (host == "search.brave.com" && (path == "/search" || path == "/search/")) paramName = "q";
            break;
    }
    if (paramName.empty()) return {};

    const size_t queryEnd = (fragStart == std::string_view::npos) ? url.size() : fragStart;
    const std::string_view queryPart = url.substr(queryStart + 1, queryEnd - (queryStart + 1));
    size_t pos = 0;
    while (pos < queryPart.size()) {
        size_t amp = queryPart.find('&', pos);
        if (amp == std::string_view::npos) amp = queryPart.size();
        const std::string_view pair = queryPart.substr(pos, amp - pos);
        pos = amp + 1;
        const size_t eq = pair.find('=');
        if (eq == std::string_view::npos) continue;
        std::string key = decodeSearchParam(pair.substr(0, eq));
        for (auto& ch : key) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        if (key != paramName) continue;

        std::string value = decodeSearchParam(pair.substr(eq + 1));
        const size_t first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return {};
        const size_t last = value.find_last_not_of(" \t\r\n");
        value = value.substr(first, last - first + 1);
        if (value.empty()) return {};

        // Match Safari 27 SearchProvidersController anti-spoofing rules:
        // reject control chars, any dot (domain/host-like query), or a
        // scheme-like colon before the first whitespace.
        bool seenSpace = false;
        for (unsigned char ch : value) {
            if (ch < 0x20 || ch == 0x7f || ch == '.') return {};
            if (ch == ' ' || ch == '\t') seenSpace = true;
            else if (ch == ':' && !seenSpace) return {};
        }
        return value;
    }
    return {};
}

static std::string tabDomain(const BrowserTab& tab) {
    if (tab.address.empty()) return "Start Page";
    auto host = tabHost(tab.address);
    if (host.empty()) return tab.address;
    for (auto& ch : host) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return host.starts_with("www.") ? host.substr(4) : host;
}

std::string BrowserToolbar::displayAddress(const BrowserTab& tab) const {
    if (tab.address.empty()) return "Start Page";
    if (tab.address.starts_with("safarium://")) return addressPrompt;
    if (showFullWebsiteAddress) return tab.address;
    if (auto query = reflectedSearchQuery(tab); !query.empty()) return query;
    return tabDomain(tab);
}

void BrowserToolbar::arrangeTabs(bool byWebsite) {
    std::vector<int> order(tabs.size());
    std::iota(order.begin(), order.end(), 0);
    auto lower = [](std::string value) {
        for (auto& ch : value) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return value;
    };
    std::vector<std::string> titles, domains;
    for (const auto& tab : tabs) {
        titles.push_back(lower(tab.title));
        domains.push_back(lower(tabDomain(tab)));
    }
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        if (tabs[a].pinned != tabs[b].pinned) return tabs[a].pinned;
        if (byWebsite && domains[a] != domains[b]) return domains[a] < domains[b];
        return titles[a] < titles[b];
    });
    applyOrder(order);
}

void BrowserToolbar::applyOrder(const std::vector<int>& order) {
    dismissTabPreview();
    dropFromSlots_.clear();
    auto original = std::move(tabs);
    tabs.clear();
    const int current = selected;
    auto oldSelection = std::move(selection_);
    int oldAnchor = anchor_;
    clearSelection();
    for (int n : order) {
        if (n == oldAnchor) anchor_ = int(tabs.size());
        if (oldSelection.contains(n)) selection_.insert(int(tabs.size()));
        if (n == current) selected = int(tabs.size());
        tabs.push_back(std::move(original[n]));
    }
    departing_ = -1;
    if (onReorder) onReorder(order);
    layout(width_, height_);
}

void BrowserToolbar::moveTab(int from, int to) {
    if (from == to || from < 0 || from >= int(tabs.size()) || to < 0 || to >= int(tabs.size())) return;
    const int pins = std::count_if(tabs.begin(), tabs.end(), [](const auto& t) { return t.pinned; });
    to = tabs[from].pinned ? std::min(to, pins - 1) : std::max(to, pins);
    if (from == to) return;
    std::vector<int> order;
    for (int j = 0; j < int(tabs.size()); ++j) if (j != from) order.push_back(j);
    order.insert(order.begin() + to, from);
    applyOrder(order);
}

void BrowserToolbar::openRecent() {
    auto plus = actionHit(CustomToolbarItem::newTab);
    const auto* group = actionGroupFor(plus.part);
    if (!group) return;
    auto cell = group->cell(plus.i);
    std::vector<ContextMenu::Item> items = {{"Recently Closed Tabs", 0, false}};
    items.front().reserveIcon = true;
    for (int i = 0; i < std::min(10, int(recentlyClosed.size())); ++i) {
        auto &tab = recentlyClosed[i];
        ContextMenu::Item item{tab.title.empty() ? "Start Page" : tab.title, RecentBase + i};
        item.artwork = tab.favicon;
        if (!item.artwork) {
            item.symbol = "sf:globe";
            item.symbolSize = 10.5f;
        }
        items.push_back(std::move(item));
    }
    items.push_back({});
    ContextMenu::Item customize{"Customize Toolbar…", 0, true, {}, "sf:wrench"};
    customize.action = [this] { send(Action::CustomizeToolbar, -1); };
    items.push_back(std::move(customize));
    recentMenu_ = true;
    menuTrigger_ = plus;
    const float recentW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_, 187.f, 360.f);
    menu_.openPullDown({std::round(cell.x), cell.bottom() - 1}, std::move(items), width_ + popupRoom_, height_,
                       recentW);
    menu_.trackOpeningPress(mouse_);
}
bool BrowserToolbar::openHistory(Hit h, bool alternate, bool openingPress) {
    if (h.part != Part::Nav || !prepareHistoryMenu) return false;
    std::vector<ContextMenu::Item> items;
    prepareHistoryMenu(h.i == 1, alternate, items);
    if (items.empty()) return false;
    menuTrigger_ = h;
    items.push_back({});
    ContextMenu::Item customize{"Customize Toolbar…", 0, true, {}, "sf:wrench"};
    customize.action = [this] { send(Action::CustomizeToolbar, -1); };
    items.push_back(std::move(customize));
    const auto cell = nav_.cell(h.i);
    const float histW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_, 160.f, 340.f);
    menu_.openPullDown({cell.x, cell.bottom() - 1}, std::move(items), width_, height_, histW);
    if (openingPress) menu_.trackOpeningPress(mouse_);
    return true;
}
void BrowserToolbar::context(Hit h, bool alternate) {
    menuTrigger_ = {};
    if (openHistory(h, alternate, false)) return;
    if (actionItem(h) == CustomToolbarItem::newTab) {
        openRecent();
        return;
    }
    menuTab_ = selected;
    std::vector<ContextMenu::Item> items;
    if (h.part == Part::Extension) {
        menuTrigger_ = h;
        items = {{"Manage Extension…"}};
        items.front().action = [this, i = h.i] { send(Action::ManageExtension, i); };
        if (prepareExtensionMenu) prepareExtensionMenu(h.i, items);
        const float extW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_);
        menu_.open(mouse_, std::move(items), width_, height_, true, extW);
        return;
    }
    if (h.part == Part::Reload) {
        menuTab_ = h.i;
        menuTrigger_ = h;
        items = {{"Reload Page"}, {}, {"Reload Without Content Blockers"}};
        items[0].action = [this, i = h.i] { send(Action::Reload, i); };
        items[2].action = [this, i = h.i] { send(Action::ReloadWithoutContentBlockers, i); };
        const float relW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_);
        menu_.open(mouse_, std::move(items), width_, height_, true, relW);
        return;
    }
    if (h.part == Part::Tab || h.part == Part::Close || h.part == Part::Page ||
        h.part == Part::Audio || h.part == Part::DistractionBadge || h.part == Part::Translate) {
        menuTab_ = h.i;
        menuTrigger_ = {Part::Tab, h.i};
        if (selection_.contains(h.i)) {
            auto count = std::to_string(selection_.size()) + " Tabs";
            bool pinned = true, canPin = false;
            for (int i : selection_) {
                pinned &= tabs[i].pinned;
                canPin |= tabs[i].pinned || tabs[i].isWebPage();
            }
            items = {{"Reload " + count, Reload},
                     {(pinned ? "Unpin " : "Pin ") + count, PinSelection, canPin},
                     {"Duplicate " + count, DuplicateSelection}, {},
                     {"Close " + count, CloseSelection}};
            if (selection_.size() < tabs.size()) items.push_back({"Close Other Tabs", CloseUnselected});
            items.push_back({});
            items.push_back({"Deselect Tabs", ClearSelection});
        } else {
            const auto& tab = tabs[h.i];
            items = {{tab.pinned ? "Unpin Tab" : "Pin Tab", TogglePin, tab.pinned || tab.isWebPage()},
                     {"Duplicate Tab", Duplicate}};
            if (tabs.size() > 1) {
                items.push_back({});
                items.push_back({"Close Tab", Close});
                items.push_back({"Close Other Tabs", CloseOthers});
                if (h.i > 0) items.push_back({"Close Tabs to the Left", CloseLeft});
                if (h.i + 1 < int(tabs.size())) items.push_back({"Close Tabs to the Right", CloseRight});
            }
            items.push_back({});
            items.push_back({"Arrange Tabs By", 0, tabs.size() > 1, {{"Title", SortTitle}, {"Website", SortSite}}});
        }
        if (prepareTabMenu) prepareTabMenu(h.i, items);
    } else if (h.part == Part::Editor) {
        items = {{"Copy Address", Copy, !edit_.text.empty()}, {"Select All", Edit}};
    } else if (mouse_.y < 52) {
        ContextMenu::Item customize{"Customize Toolbar…", 0, true};
        customize.action = [this] { send(Action::CustomizeToolbar, -1); };
        items = {std::move(customize)};
        const float custW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_);
        menu_.open(mouse_, std::move(items), width_, height_, true, custW);
        return;
    } else {
        items = {{"Back", Back, canGoBack},
                 {"Forward", Forward, canGoForward},
                 {"Reload Page", Reload},
                 {},
                 {"Copy Address", Copy, !tabs[selected].address.empty()}};
    }
    const float ctxW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_);
    menu_.open(mouse_, std::move(items), width_, height_, true, ctxW);
}
void BrowserToolbar::command(int id) {
    int i = menuTab_;
    if (id <= 0) return;
    if (id >= RecentBase && id < TabBase) {
        int index = id - RecentBase;
        if (index < int(recentlyClosed.size())) send(Action::Reopen, index);
        return;
    }
    if (id >= TabBase) {
        select(id - TabBase);
        return;
    }
    if (i < 0 || i >= int(tabs.size())) return;
    switch (id) {
    case TogglePin:
        togglePin(i);
        break;
    case PinSelection:
        togglePinnedSelection();
        break;
    case Duplicate:
        send(Action::Duplicate, i);
        break;
    case DuplicateSelection:
        send(Action::DuplicateSelection, i);
        break;
    case Close:
        closeTab(i);
        break;
    case CloseSelection:
        closeSelection();
        break;
    case CloseUnselected: {
        if (selection_.empty()) break;
        std::vector<int> closing;
        for (int j = 0; j < int(tabs.size()); ++j)
            if (!selection_.contains(j)) closing.push_back(j);
        closeIndices(std::move(closing));
        break;
    }
    case ClearSelection:
        clearSelection();
        break;
    case CloseOthers:
        closeTabsAround(i, CloseRange::Others);
        break;
    case CloseLeft:
        closeTabsAround(i, CloseRange::Left);
        break;
    case CloseRight:
        closeTabsAround(i, CloseRange::Right);
        break;
    case SortTitle:
    case SortSite:
        arrangeTabs(id == SortSite);
        break;
    case Reload:
        send(Action::Reload, i);
        break;
    case Copy:
        setClipboardText(editing_ ? edit_.text : tabs[i].address);
        send(Action::CopyAddress, i);
        break;
    case Edit:
        if (editing_)
            edit_.selectAll(time_);
        else
            focusAddress();
        break;
    case New:
        newTab();
        break;
    case Sidebar:
        send(Action::Sidebar, selected);
        break;
    case ShowOverview:
        send(Action::Overview, selected);
        break;
    case Back:
        send(Action::Back, i);
        break;
    case Forward:
        send(Action::Forward, i);
        break;
    }
}
void BrowserToolbar::activateToolbarItem(CustomToolbarItem item) {
    switch (item) {
    case CustomToolbarItem::downloads:
        downloads.toggle(); break;
    case CustomToolbarItem::share:
        send(Action::Share, selected); break;
    case CustomToolbarItem::newTab:
        newTab(); break;
    case CustomToolbarItem::tabOverview:
        send(Action::Overview, selected); break;
    case CustomToolbarItem::reload:
        send(Action::Reload, selected); break;
    default:
        if (onCustomAction) onCustomAction(item);
        break;
    }
}

void BrowserToolbar::activate(Hit h) {
    menuTab_ = selected;
    switch (h.part) {
    case Part::Light:
        if (windowAction) windowAction(h.i);
        break;
    case Part::Nav:
        send(h.i == 0 ? Action::Back : Action::Forward, selected);
        break;
    case Part::Extension:
        send(Action::Extension, h.i);
        break;
    case Part::Side:
        if (sidebarHeader_ && !h.i) newTab();
        else if (sidebarHeader_ || sidebarPrivateLabel_ || !h.i)
            send(Action::Sidebar, selected);
        else {
            menuTrigger_ = h;
            std::vector<ContextMenu::Item> items = {{"New Tab", New}, {}};
            for (int i = 0; i < int(tabs.size()); ++i)
                items.push_back({tabs[i].title, TabBase + i});
            const float sideW = safarium::measureContextMenuWidth(menu_, items, lastRenderer_, 120.f, 320.f);
            menu_.open({side_.frame.x, 47}, std::move(items), width_, height_, false, sideW);
        }
        break;
    case Part::Profile:
        menuTrigger_ = h;
        if (prepareProfileMenu) prepareProfileMenu();
        if (!profileItems.empty()) {
            const float profW = safarium::measureContextMenuWidth(menu_, profileItems, lastRenderer_, 210.f, 340.f) + 28.f;
            menu_.openPullDown({std::round(profile_.frame.x), profile_.frame.bottom() + 4.f}, profileItems, width_, height_, profW);
        }
        break;
    case Part::LeftTools:
    case Part::Tools:
    case Part::Privacy:
        if (auto item = actionItem(h)) activateToolbarItem(*item);
        break;
    case Part::Reload:
        send(pageLoading ? Action::Stop : Action::Reload, selected);
        break;
    case Part::DistractionCancel:
        if (onDistractionControlFinished) onDistractionControlFinished(false);
        break;
    case Part::DistractionDone:
        if (distractionHiddenSessionCount_ > 0 && onDistractionControlFinished) onDistractionControlFinished(true);
        break;
    case Part::Translate:
        menuTrigger_ = h;
        if (prepareTranslateMenu) prepareTranslateMenu();
        if (!translateItems.empty()) {
            const auto previousStyle = menu_.style;
            menu_.style.rowHeight = 26;
            menu_.style.separatorHeight = 8;
            menu_.style.popoverPadding = 6;
            menu_.style.popoverPaddingY = 7;
            menu_.style.separatorInset = 8;
            menu_.style.separatorThickness = .5f;
            menu_.style.selectionInsetY = 1;
            menu_.style.selectionRadius = 7;
            const bool hasIndicator = selected >= 0 && selected < int(tabs.size()) && bool(tabs[selected].pageIndicator);
            const bool hasBadge = !overviewActive && hiddenDistractingItemsCount_ > 0;
            const Rect r = visualTabRect(selected);
            const auto ui = controls(r, false, hasIndicator, hasBadge);
            const float anchorX = translateButtonX(ui, hasIndicator, hasBadge);
            const float menuW = std::clamp(safarium::measureContextMenuWidth(menu_, translateItems, lastRenderer_) + 12.f, 200.f, 260.f);
            menu_.openPopover({std::floor(anchorX), 41}, translateItems, width_, height_, menuW);
            menu_.style = previousStyle;
        }
        break;
    case Part::DistractionBadge:
    case Part::Page:
        menuTrigger_ = h;
        if (preparePageMenu) preparePageMenu();
        if (!pageItems.empty()) {
            const auto previousStyle = menu_.style;
            menu_.style.rowHeight = 28;
            menu_.style.separatorHeight = 18;
            menu_.style.popoverPadding = 16;
            menu_.style.popoverPaddingY = 16;
            menu_.style.separatorInset = 0;
            menu_.style.separatorThickness = 1;
            menu_.style.selectionInsetY = 0;
            menu_.style.selectionRadius = 6;
            const bool hasIndicator = selected >= 0 && selected < int(tabs.size()) && bool(tabs[selected].pageIndicator);
            const bool hasBadge = !overviewActive && hiddenDistractingItemsCount_ > 0;
            const Rect r = visualTabRect(selected);
            const auto ui = controls(r, false, hasIndicator, hasBadge);
            const float anchorX = h.part == Part::DistractionBadge ? distractionBadgeX(ui, hasIndicator) : ui.page;
            menu_.openPopover({std::floor(anchorX), 41}, pageItems, width_, height_, 264);
            menu_.style = previousStyle;
        } else {
            std::vector<ContextMenu::Item> pageFallback = {{"Reload Page", Reload}, {"Edit Address", Edit}, {"Copy Address", Copy}};
            const float fbW = safarium::measureContextMenuWidth(menu_, pageFallback, lastRenderer_);
            menu_.open({standaloneAddress() ? tabRect(selected).x : tabRect(selected).right() - fbW, 47},
                       std::move(pageFallback), width_, height_, false, fbW);
        }
        break;
    case Part::Audio:
        if (onAction) onAction(Action::Audio, h.i);
        break;
    case Part::Close:
        closeTab(h.i);
        break;
    case Part::Tab:
        if (h.i == selected)
            focusAddress();
        else
            select(h.i);
        break;
    default:
        break;
    }
}

bool BrowserToolbar::input(const InputEvent &e) {
    using E = InputEvent;
    if (e.type == E::FocusGained) {
        active_ = true;
        return false;
    }
    if (dragging_ && tabs.size() > 1 && !reducedMotion_ &&
        (e.type == E::Cancel || e.type == E::FocusLost ||
         (e.type == E::KeyDown && e.keyCode == KeyCode::Escape)) &&
        down_.i >= first_ && down_.i < first_ + visible_ && first_ + visible_ <= int(tabs.size()) &&
        int(dragSlots_.size()) == visible_) {
        dropFromSlots_.assign(tabs.size(), {});
        std::copy(dragSlots_.begin(), dragSlots_.end(), dropFromSlots_.begin() + first_);
        auto row = drag_;
        row.elapsed = 0;
        dropFromSlots_[down_.i] = row.frame(dragHomeRect_, track_, origin_, mouse_).inset(-2.5f, -3.f);
        dropElapsed_ = 0;
        dropDuration_ = Metrics::kTabReflowDuration;
        reorderLift_.land(down_.i);
    }
    if (e.type == E::FocusLost || e.type == E::Cancel) {
        if (editing_ && addressInput) addressInput(e, addressPanel());
        resetAddressScroll();
        dismissTabPreview();
        recentMenu_ = false;
        departing_ = -1;
        if (e.type == E::FocusLost) {
            active_ = false;
            if (!editing_) addressSlide_.elapsed = 0;
        }
        cancel();
        menu_.close();
        downloads.close();
        hover_ = {};
        mouse_ = {-100, -100};
        updateButtonTracking(0);
        return false;
    }
    if (e.type == E::PointerLeave) {
        cancelPagePress();
        dismissTabPreview();
        if (down_.part == Part::Tab) return true;
        dwell_ = 0;
        hover_ = {};
        mouse_ = {-100, -100};
        updateButtonTracking(0);
        downloads.input(e);
        menu_.input(e);
        return false;
    }
    if (e.type == E::GestureContacts || e.type == E::Magnify || e.type == E::SmartMagnify)
        return false;
    if (e.type != E::MouseMove || (hover_.part != Part::Tab && (mouse_ - Vec2{e.x, e.y}).lenSq() > 4))
        dwell_ = 0;
    if (e.type != E::KeyDown) mouse_ = {e.x, e.y};
    if (e.type == E::KeyDown || e.type == E::Scroll || e.type == E::ContextMenu ||
        e.type == E::MiddleMouseDown) {
        dismissTabPreview();
    }
    if (e.type == E::MouseDown) {
        detachedPreviewRelative_ = {};
        if (previewTab_ >= 0 && previewFrame_.contains(mouse_)) {
            previewPressed_ = true;
            return true;
        }
        dismissTabPreview();
    }
    if (e.type == E::MouseUp && previewPressed_) {
        int index = previewTab_;
        bool selectPreview = index >= 0 && previewFrame_.contains(mouse_);
        dismissTabPreview();
        if (selectPreview) select(index);
        return true;
    }
    if (e.type == E::MouseMove) {
        if (previewPressed_) return true;
        updateTabPreview(0);
        if (previewTab_ >= 0 && previewFrame_.contains(mouse_)) return true;
    }
    if (e.type == E::KeyDown && e.ctrl && e.keyCode == KeyCode::Tab) {
        menu_.close();
        downloads.close();
        recentMenu_ = false;
    }
    if (menu_.isOpen()) {
        const bool wasTranslate = (menuTrigger_.part == Part::Translate);
        const bool page = menu_.anchored() && !wasTranslate;
        int id = menu_.input(e);
        if (!menu_.isOpen()) {
            recentMenu_ = false;
            menuTrigger_ = {};
        }
        if (id && wasTranslate) {
            if (onTranslateItem) onTranslateItem(id);
        } else if (id && page) {
            if (onPageItem) onPageItem(id);
        } else if (id)
            command(id);
        updateButtonTracking(0);
        return true;
    }
    if (downloads.isOpen() && downloads.input(e)) return true;
    Hit h = hit(mouse_);
    if (e.type == E::MiddleMouseDown) {
        if (distractionControlActive_) return h.part == Part::DistractionStatus || h.part == Part::DistractionCancel || h.part == Part::DistractionDone;
        if (standaloneAddress() || !addressVisible() || down_.part != Part::Empty) return false;
        // Capture the tab, including its accessories, without selecting it.
        const int i = tabAt(mouse_);
        if (i >= 0 && !tabs[i].pinned && tabs.size() > 1) {
            down_ = {Part::MiddleClose, i};
            return true;
        }
        return false;
    }
    if (e.type == E::MiddleMouseUp) {
        if (down_.part != Part::MiddleClose) return false;
        int i = down_.i;
        cancel();
        if (i < int(tabs.size()) && tabs.size() > 1 && !tabs[i].pinned && tabAt(mouse_) == i) closeTab(i);
        return true;
    }
    if (e.type == E::KeyDown) {
        if (down_.part != Part::Empty && e.keyCode != KeyCode::Escape) {
            cancel();
        }
        if (e.keyCode == KeyCode::Escape) {
            bool used = editing_ || down_.part != Part::Empty || !selection_.empty();
            clearSelection();
            editing_ = false;
            cancel();
            return used;
        }
#ifdef __APPLE__
        const bool primaryShortcut = e.cmd && !e.ctrl;
        const bool tabCycle = e.ctrl && !e.cmd && !e.alt && e.keyCode == KeyCode::Tab;
#else
        const bool primaryShortcut = (e.ctrl || e.cmd) && !(e.ctrl && e.alt);
        const bool tabCycle = (e.ctrl || e.cmd) && !e.alt && e.keyCode == KeyCode::Tab;
#endif
        if (tabCycle) {
            int count = int(tabs.size());
            if (count > 1) select(nextTabIndex(selected, count, e.shift));
            return true;
        }
        if (primaryShortcut) {
            if (!e.alt && e.shift && (e.ch == '[' || e.ch == ']' || e.ch == '{' || e.ch == '}')) {
                bool back = (e.ch == '[' || e.ch == '{');
                int count = int(tabs.size());
                if (count > 1) select(nextTabIndex(selected, count, back));
                return true;
            }
            if (e.ch == 'l' && e.alt && !e.shift && (customization || showDownloads)) {
                editing_ = false;
                downloads.toggle();
                if (customization) layout(width_, height_);
                return true;
            }
            if (editing_ && !e.alt && !e.shift && e.ch == 'c' && edit_.selMin() == 0 && edit_.selMax() == edit_.text.size() &&
                edit_.text == editableAddressForTab(tabs[selected]) && !edit_.text.empty()) {
                setClipboardText(tabs[selected].address);
                return true;
            }
            if (!e.alt && !e.shift && e.ch == 'l') {
                focusAddress();
                return true;
            }
            if (!e.alt && !e.shift && e.ch == 't') {
                newTab();
                return true;
            }
            if (!e.alt && e.ch == 'w') {
                if (e.shift && windowAction) windowAction(0);
                else closeSelection();
                return true;
            }
            if (!e.alt && !e.shift && cmdNumberSwitch && e.ch >= '1' && e.ch <= '9') {
                select(e.ch == '9' ? int(tabs.size()) - 1 : e.ch - '1');
                return true;
            }
        }
        if (!editing_) return false;
        if (addressKey && addressKey(e)) return true;
        addressCompletion = {};
        auto before = edit_.text;
        if (edit_.handleKey(e, time_) == TextEditAction::Submitted) {
            editing_ = false;
            if (!edit_.text.empty()) {
                if (onAppLink && onAppLink(edit_.text)) return true;
                if (edit_.text != editableAddressForTab(tabs[selected])) tabs[selected].address = edit_.text;
                send(Action::Navigate, selected);
            }
        } else if (onAddressEdited && edit_.text != before) {
            resetAddressScroll();
            onAddressEdited(edit_.text);
        }
        return true;
    }
    if (e.type == E::ContextMenu) {
        if (editing_ && active_ && addressPanel().contains(mouse_)) return true;
        if (h.part == Part::Empty && mouse_.y >= safarium::Metrics::kToolbarHeight) return false;
        cancel();
        // In Separate and Vertical modes the address pill is not a tab handle.
        if (h.part == Part::DistractionStatus || h.part == Part::DistractionCancel || h.part == Part::DistractionDone) return true;
        if (standaloneAddress() && (h.part == Part::Tab || h.part == Part::Page || h.part == Part::Reload || h.part == Part::Translate)) {
            menuTrigger_ = {};
            menuTab_ = selected;
            std::vector<ContextMenu::Item> addrItems{{"Edit Address", Edit}, {"Copy Address", Copy, !tabs[selected].address.empty()}};
            const float addrW = safarium::measureContextMenuWidth(menu_, addrItems, lastRenderer_);
            menu_.open(mouse_, std::move(addrItems), width_, height_, true, addrW);
        } else context(h, e.alt);
        updateButtonTracking(0);
        return true;
    }
    if (e.type == E::Scroll) return scrollAddressPanel(e);
    if (editing_ && active_ && drawAddressContent && addressPanel().contains(mouse_) &&
        e.type != E::KeyDown && down_.part != Part::Editor) {
        if (addressInput) addressInput(e, addressPanel());
        return true;
    }
    if (e.type == E::MouseDown) {
        const bool dismissingAddress = editing_ && h.part != Part::Editor;
        cancel();
        if (!standaloneAddress() && h.part == Part::Tab && tabs.size() > 1) {
            if (e.shift) gesture_ = SelectionGesture::Range;
            else if (e.cmd || e.ctrl) gesture_ = SelectionGesture::Toggle;
        }
        if (h.part == Part::Translate && (prepareTranslateMenu || !translateItems.empty())) {
            editing_ = false;
            activate(h);
            menu_.trackOpeningPress(mouse_);
            updateButtonTracking(0);
            return true;
        }
        if (h.part == Part::Editor) {
            addressCompletion = {};
            // A press inside a selection is ambiguous until it moves or
            // releases. Keep the selected bytes intact for the drag source.
            const float x = e.x - edit_.lastTextOriginX + edit_.scrollX;
            pendingTextDrag_ = onDragAddressText && e.clickCount <= 1 && !e.shift &&
                edit_.hasSelection() && x >= edit_.xAtByte(edit_.selMin()) && x < edit_.xAtByte(edit_.selMax());
            if (!pendingTextDrag_) edit_.handleMouseDown(e.x, e.clickCount, e.shift, time_);
        } else {
            addressCompletion = {};
            editing_ = false;
        }
        down_ = h;
        origin_ = mouse_;
        hover_ = h;
        updateButtonTracking(0);
        return h.part != Part::Empty || (dismissingAddress && mouse_.y < safarium::Metrics::kToolbarHeight);
    }
    if (e.type == E::MouseMove) {
        if (h != down_) cancelPagePress();
        if (down_.part == Part::Editor && pendingTextDrag_) {
            if (std::hypot(mouse_.x - origin_.x, mouse_.y - origin_.y) < 4.f) return true;
            const auto text = edit_.selectedText();
            pendingTextDrag_ = false;
            if (!text.empty() && onDragAddressText && onDragAddressText(text)) {
                cancel(); // Native dragging consumes the release.
                return true;
            }
            edit_.handleMouseDown(origin_.x, 1, false, time_);
        }
        if (down_.part == Part::Editor) edit_.handleMouseDrag(e.x, time_);
        const bool tabPress = down_.part == Part::Tab;
        const bool tabMoved = tabPress && startsTabDrag(track_, origin_, mouse_, false, tabs.size() == 1);
        const bool separateAddress = standaloneAddress() && tabs.size() > 1;
        if (separateAddress && tabMoved)
            standaloneDragCancelled_ = true;
        if (!separateAddress && tabPress && (dragging_ || tabMoved)) {
            if (!dragging_) {
                const int oldFirst = first_;
                const int oldSelected = selected;
                std::vector<Rect> preSlots(visible_);
                for (int j = 0; j < visible_; ++j)
                    preSlots[j] = visualTabRect(first_ + j);
                const Rect preHome = visualTabRect(down_.i);
                const Vec2 delta = mouse_ - origin_;
                const float dist = std::sqrt(delta.lenSq());
                const Vec2 thresholdOrigin = dist > 5.f ? (origin_ + delta * (5.f / dist)) : origin_;
                const bool switchingBg = down_.i != selected && gesture_ == SelectionGesture::None;
                if (switchingBg) {
                    const Hit pressedTab = down_;
                    const Vec2 curMouse = mouse_;
                    select(pressedTab.i);
                    departing_ = -1;
                    previousSlots_.clear();
                    down_ = pressedTab;
                    mouse_ = curMouse;
                }
                if (down_.i < first_ || down_.i >= first_ + visible_) {
                    cancel();
                    return true;
                }
                origin_ = thresholdOrigin;
                drag_.rowBreakaway = 0.f;
                drag_.rowResistance = 1.f;
                const bool canAnimateMorph = !reducedMotion_ &&
                                             first_ == oldFirst && int(preSlots.size()) == visible_ && preHome.w > 0.f;
                dragPreHome_ = preHome.w > 0 ? preHome : tabRect(down_.i);
                layoutReorderSlots();
                dragMorphElapsed_ = canAnimateMorph ? 0.f : transition.duration;
                dragDepartingTab_ = switchingBg && canAnimateMorph ? oldSelected : -1;
                dragEdgeScrollAccum_ = 0.f;
                dragHomeRect_ = canAnimateMorph ? dragPreHome_ : dragTargetHome_;
                dragVelocities_.assign(visible_, 0.f);
                dragSlots_.resize(visible_);
                dragStartWidths_.resize(visible_);
                for (int j = 0; j < visible_; ++j) {
                    dragSlots_[j] = canAnimateMorph ? preSlots[j] : reorderSlots_[j];
                    dragStartWidths_[j] = dragSlots_[j].w;
                }
                dragTrack_ = track_;
                dropFromSlots_.clear();
                reorderLift_.begin(reducedMotion_, down_.i);
                dragging_ = true;
                target_ = down_.i;
                addressSlide_.elapsed = 0;
                departing_ = -1;
            }
            updateDrag();
        }
        hover_ = active_ ? h : Hit{};
        updateButtonTracking(0);
        return down_.part != Part::Empty || (active_ && h.part != Part::Empty);
    }
    if (e.type == E::MouseUp) {
        auto pressed = down_;
        if (pressed.part == Part::Editor && pendingTextDrag_)
            edit_.handleMouseDown(origin_.x, 1, false, time_);
        const bool consumed = pagePressConsumed_;
        auto gesture = gesture_;
        bool drag = dragging_;
        bool addressDrag = standaloneDragCancelled_;
        if (drag) updateDrag();
        bool detached = drag_.outside;
        int to = target_;
        std::vector<Rect> releaseFrames;
        std::vector<Rect> detachFrames;
        if (drag && !detached && !reducedMotion_) {
            const int from = pressed.i;
            const int pins = std::count_if(tabs.begin(), tabs.end(), [](const auto& t) { return t.pinned; });
            to = tabs[from].pinned ? std::min(to, pins - 1) : std::max(to, pins);
            releaseFrames.resize(tabs.size());
            for (int j = 0; j < visible_; ++j)
                releaseFrames[first_ + j] = dragSlots_[j];
            const Rect release = visualTabRect(from);
            releaseFrames.erase(releaseFrames.begin() + from);
            releaseFrames.insert(releaseFrames.begin() + to, release);
        } else if (drag && detached && !reducedMotion_ && int(dragSlots_.size()) == visible_) {
            detachFrames.resize(tabs.size());
            for (int j = 0; j < visible_; ++j)
                detachFrames[first_ + j] = dragSlots_[j];
        }
        cancel();
        hover_ = h;
        updateButtonTracking(0);
        if (addressDrag || consumed) return true;
        if (drag) {
            if (!detached) {
                moveTab(pressed.i, to);
                if (!releaseFrames.empty()) reorderLift_.land(to, pressed.i);
                dropFromSlots_ = std::move(releaseFrames);
                dropElapsed_ = 0;
                dropDuration_ = Metrics::kTabReflowDuration;
            } else {
                detachSlots_ = std::move(detachFrames);
                if (onTabDetach) onTabDetach(pressed.i, mouse_);
                detachSlots_.clear();
            }
        } else if (gesture != SelectionGesture::None) {
            if (visualTabRect(pressed.i).contains(mouse_))
                modifySelection(pressed.i, gesture == SelectionGesture::Range);
        } else if (pressed.part == Part::Tab && (pressed.i == selected || visualTabRect(pressed.i).contains(mouse_))) {
            activate(pressed);
        } else if (pressed == h) {
            activate(h);
            updateButtonTracking(0);
        }
        return pressed.part != Part::Empty;
    }
    return false;
}

void BrowserToolbar::layoutReorderSlots() {
    using namespace safarium::Metrics;
    // Keep the address layout intact for release. While dragging, all
    // visible tabs within a group share the space, including the active one.
    const int from = down_.i - first_;
    int pins = 0;
    while (pins < visible_ && tabs[first_ + pins].pinned) ++pins;
    const int regular = visible_ - pins;
    const float gaps = (pins && regular ? kTabPinnedGroupGap : 0.f) +
                       std::max(0, regular - 1) * kTabInterGap;
    const float span = std::max(0.f, track_.w - gaps);
    const float pinWidth = pins ? std::min(36.f, span / visible_) : 0.f;
    const float width = regular ? (span - pins * pinWidth) / regular : 0.f;
    float x = track_.x + (regular ? 0.f : (span - pins * pinWidth) * .5f);
    reorderSlots_.resize(visible_);
    for (int j = 0; j < visible_; ++j) {
        const float w = j < pins ? pinWidth : width;
        reorderSlots_[j] = {x, track_.y, w, track_.h};
        x += w;
        if (j + 1 >= pins) x += j + 1 == pins ? kTabPinnedGroupGap : kTabInterGap;
    }
    // Keep the same point under the pointer as the lifted tab narrows.
    dragTargetHome_ = reorderSlots_[from];
    const float grab = clampf((origin_.x - dragPreHome_.x) / std::max(1.f, dragPreHome_.w), 0.f, 1.f);
    dragTargetHome_.x = dragPreHome_.x + (dragPreHome_.w - dragTargetHome_.w) * grab;
}

void BrowserToolbar::updateDrag() {
    drag_.outside = drag_.preview = tabs.size() == 1 || tabOutsideStrip(track_, mouse_, drag_.outside);
    if (reducedMotion_) drag_.elapsed = drag_.outside ? 1.f : 0.f;
    if (drag_.outside) return;
    const int from = down_.i - first_;
    if (from < 0 || from >= visible_ || int(reorderSlots_.size()) != visible_) return;

    const float dx = mouse_.x - origin_.x;
    auto desired = dragTargetHome_;
    desired.x += dx;
    const int current = std::clamp(target_ - first_, 0, visible_ - 1);
    int to = drag_.targetSlot(reorderSlots_, desired, current, std::min(3.5f, desired.w * .12f));
    // Redistributing the address width alone must not swap a neighbor.
    if (std::abs(dx) < desired.w * .35f) to = from;
    while (to != from && tabs[first_ + to].pinned != tabs[down_.i].pinned)
        to += to > from ? -1 : 1;
    target_ = first_ + to;
}

void BrowserToolbar::dismissTabPreview() {
    if (pendingPreview_ >= 0) suppressedPreview_ = pendingPreview_;
    else if (previewTab_ >= 0) suppressedPreview_ = previewTab_;
    else if (addressPreview_ >= 0) suppressedPreview_ = addressPreview_;
    addressPreview_ = previewTab_ = pendingPreview_ = -1;
    previewDelay_ = previewExit_ = previewGlide_ = 0;
    previewPressed_ = false;
    previewFrame_ = {};
}

Rect BrowserToolbar::tabPreviewAnchor(int index) const {
    if (tabLayout == "separate" && separateTabRect) return separateTabRect(index);
    if (standaloneAddress()) return {};
    return visualTabRect(index);
}

Rect BrowserToolbar::tabPreviewTarget(int index) const {
    const Rect anchor = tabPreviewAnchor(index);
    const float w = std::min(276.0f, width_);
    const float h = std::min(224.0f, height_ - anchor.bottom() - 6.0f);
    const float margin = std::min(10.0f, (width_ - w) * 0.5f);
    return {clampf(std::round(anchor.center().x - w / 2), margin, width_ - w - margin),
            anchor.bottom() + 6.0f, w, std::max(0.0f, h)};
}

void BrowserToolbar::updateTabPreview(float dt) {
    auto eligible = [&](int index) {
        return index >= 0 && index < int(tabs.size()) && index != selected &&
               !selection_.contains(index) && tabPreviewAnchor(index).w > 0;
    };
    if ((tabLayout != "separate" && !addressVisible()) || overviewActive || customizing || !active_ || !showTabPreviews || toolTipDelay < 0 || editing_ || dragging_ || down_.part != Part::Empty ||
        menu_.isOpen() || downloads.isOpen() || (previewTab_ >= 0 && !eligible(previewTab_))) {
        dismissTabPreview();
        return;
    }
    if (previewPressed_) return;
    const auto field = hit(mouse_);
    const bool overAddress = field.part == Part::Tab && field.i == selected &&
        selected >= 0 && selected < int(tabs.size()) && !tabs[selected].address.empty() &&
        !tabs[selected].address.starts_with("safarium://");
    if (overAddress) {
        // The address field has a passive title tip, never a selectable thumbnail.
        if (previewTab_ >= 0) dismissTabPreview();
        if (suppressedPreview_ == selected || addressPreviewVisible()) return;
        suppressedPreview_ = addressPreview_ = -1;
        if (pendingPreview_ != selected) {
            pendingPreview_ = selected;
            previewDelay_ = 0;
        }
        previewDelay_ += dt;
        if (previewDelay_ >= toolTipDelay) {
            addressPreview_ = selected;
            pendingPreview_ = -1;
            previewDelay_ = 0;
        }
        return;
    }
    addressPreview_ = -1;
    int underPointer = -1;
    if (tabLayout == "separate" && separateTabRect) {
        for (int i = 0; i < int(tabs.size()); ++i) {
            const Rect anchor = tabPreviewAnchor(i);
            if (anchor.w > 0 && anchor.contains(mouse_)) { underPointer = i; break; }
        }
    } else if (!standaloneAddress() && field.part == Part::Tab) {
        underPointer = field.i;
    }
    int candidate = eligible(underPointer) ? underPointer : -1;
    if (candidate != suppressedPreview_) suppressedPreview_ = -1;
    if (candidate == suppressedPreview_) candidate = -1;
    if (underPointer == selected) {
        dismissTabPreview();
        return;
    }
    if (previewTab_ >= 0 && (previewFrame_.contains(mouse_) ||
        (candidate < 0 && tabPreviewAnchor(previewTab_).inset(-2).contains(mouse_)))) {
        pendingPreview_ = -1;
        previewDelay_ = previewExit_ = 0;
    } else if (candidate >= 0) {
        previewExit_ = 0;
        if (candidate == previewTab_) {
            pendingPreview_ = -1;
            previewDelay_ = 0;
        } else {
            if (pendingPreview_ != candidate) {
                pendingPreview_ = candidate;
                previewDelay_ = 0;
            }
            previewDelay_ += dt;
            if (previewDelay_ >= (previewTab_ >= 0 ? .04f : .65f)) {
                previewOrigin_ = previewTab_ >= 0 ? previewFrame_ : tabPreviewTarget(candidate);
                previewTab_ = candidate;
                pendingPreview_ = -1;
                previewDelay_ = 0;
                previewGlide_ = 0;
            }
        }
    } else {
        pendingPreview_ = -1;
        previewDelay_ = 0;
        previewExit_ += dt;
        if (previewTab_ >= 0 && previewExit_ >= .14f) dismissTabPreview();
    }
    if (previewTab_ >= 0) {
        previewGlide_ = reducedMotion_ ? .15f : std::min(.15f, previewGlide_ + dt);
        const float progress = previewGlide_ / .15f;
        const float t = progress * progress * (3.0f - 2.0f * progress);
        Rect target = tabPreviewTarget(previewTab_);
        previewFrame_ = {lerpf(previewOrigin_.x, target.x, t), lerpf(previewOrigin_.y, target.y, t),
                         lerpf(previewOrigin_.w, target.w, t), lerpf(previewOrigin_.h, target.h, t)};
    }
}

void BrowserToolbar::updateLoadingProgress(uint64_t tabID, float rawProgress, bool loading, const std::string& url) {
    const float raw = clampf(rawProgress, 0, 1);
    const auto curve = Animation::timingCurve(.22f, 1.f, .36f, 1.f);
    auto animateWidth = [&](float width, float duration) {
        loadProgressWidth_.animateTo(width, {duration, curve}, reducedMotion_);
    };
    if (tabID != loadProgressTab_) {
        loadProgressTab_ = tabID;
        loadProgressURL_ = url;
        loadProgressActive_ = loadProgressVisible_ = pageLoading = false;
        loadProgressRaw_ = loadProgressTarget_ = loadProgressGrace_ = loadProgressTrickle_ = 0;
        loadProgressWidth_.snap(0);
        loadProgressOpacity_.snap(0);
        if (!loading) return;
        if (raw > .05f && raw < .99f && immediateProgressTab_ != tabID) {
            loadProgressActive_ = loadProgressVisible_ = pageLoading = true;
            loadProgressRaw_ = raw;
            loadProgressTarget_ = clampf(raw, .08f, .95f);
            loadProgressWidth_.snap(loadProgressTarget_);
            loadProgressOpacity_.snap(1);
            loadProgressTrickle_ = .16f;
            return;
        }
    }
    const bool immediate = loading && tabID && immediateProgressTab_ == tabID;
    if (immediate) immediateProgressTab_ = 0;
    const bool restarted = loading && (immediate || !loadProgressActive_ ||
        (raw <= .05f && loadProgressRaw_ >= .20f) ||
        (!url.empty() && url != loadProgressURL_ && raw <= .15f && loadProgressTarget_ > .35f));
    loadProgressRaw_ = raw;
    if (!url.empty()) loadProgressURL_ = url;
    if (loading) {
        if (restarted) {
            loadProgressActive_ = true;
            loadProgressVisible_ = pageLoading = immediate;
            loadProgressTarget_ = clampf(raw >= .99f ? 0.f : raw, .08f, .92f);
            loadProgressWidth_.snap(0);
            loadProgressOpacity_.snap(immediate ? 1.f : 0.f);
            loadProgressGrace_ = immediate ? 0.f : .14f;
            loadProgressTrickle_ = .16f;
            if (immediate) animateWidth(loadProgressTarget_, .14f);
        } else {
            const float target = std::min(.98f, raw);
            if (target > loadProgressTarget_ + .005f) {
                loadProgressTarget_ = target;
                if (loadProgressVisible_) animateWidth(target, .20f);
            }
        }
    } else if (loadProgressActive_) {
        loadProgressActive_ = pageLoading = false;
        loadProgressGrace_ = loadProgressTrickle_ = 0;
        const bool wasVisible = loadProgressVisible_;
        loadProgressVisible_ = false;
        if (!wasVisible) {
            loadProgressWidth_.snap(0);
            loadProgressOpacity_.snap(0);
            return;
        }
        loadProgressTarget_ = 1;
        animateWidth(1, .18f);
        loadProgressOpacity_.animateTo(0, {.24f, Animation::easeOut(), .16f}, reducedMotion_);
    }
}

void BrowserToolbar::stepLoadingProgress(float dt) {
    if (loadProgressActive_) {
        if (loadProgressGrace_ > 0) {
            loadProgressGrace_ = std::max(0.f, loadProgressGrace_ - dt);
            if (loadProgressGrace_ == 0) {
                loadProgressVisible_ = pageLoading = true;
                loadProgressOpacity_.animateTo(1, {.14f, Animation::easeOut()}, reducedMotion_);
                loadProgressWidth_.animateTo(loadProgressTarget_, {.18f, Animation::timingCurve(.22f,1,.36f,1)}, reducedMotion_);
                loadProgressTrickle_ = .16f;
            }
        } else if (loadProgressVisible_ && loadProgressTarget_ < .28f) {
            loadProgressTrickle_ -= dt;
            if (loadProgressTrickle_ <= 0) {
                loadProgressTrickle_ += .16f;
                loadProgressTarget_ = std::min(.28f, loadProgressTarget_ + std::max(.008f,(.28f-loadProgressTarget_)*.16f));
                loadProgressWidth_.animateTo(loadProgressTarget_, {.16f, Animation::timingCurve(.22f,1,.36f,1)}, reducedMotion_);
            }
        }
    }
    loadProgressWidth_.tick(dt);
    loadProgressOpacity_.tick(dt);
}

void BrowserToolbar::drawLoadingProgress(const ElementContext& c, DrawList& out, Rect pill) const {
    if (overviewActive) return;
    const float editFade = clampf(1.f - addressProgress() * 2.f, 0.f, 1.f);
    const float progress = loadProgressWidth_.value();
    const float opacity = loadProgressOpacity_.value() * editFade;
    if (progress <= 0 || opacity <= .001f || pill.w <= 1 || pill.h <= 2.5f) return;
    auto color = themeFor(c).accentBlue;
    color.w *= .92f * opacity;
    // The native 2.5-point layer is clipped by the active pill's rounded mask.
    // Slice just that lower edge so the line cannot extend outside the pill.
    const float radius = std::min(pill.h*.5f, pill.w*.5f);
    const float end = pill.x + pill.w * progress;
    for (int i=0;i<5;++i) {
        const float depth = (i+.5f)*.5f;
        const float inset = radius-std::sqrt(std::max(0.f,radius*radius-(radius-depth)*(radius-depth)));
        const float left = pill.x+inset, right = std::min(end,pill.right()-inset);
        if (right>left) out.uiMainRects.push_back(makeRectCmd(c,{left,pill.bottom()-depth-.25f,right-left,.5f},0,color));
    }
}

void BrowserToolbar::showReaderAvailableHint(int tabIndex) {
    if (editing_ || overviewActive || tabIndex < 0 || tabIndex >= int(tabs.size())) return;
    if (tabs[tabIndex].readerActive || !tabs[tabIndex].isWebPage()) return;
    readerHintTab_ = tabIndex;
    readerHintElapsed_ = 0.f;
}

void BrowserToolbar::clearReaderAvailableHint() {
    readerHintTab_ = -1;
    readerHintElapsed_ = 0.f;
}

float BrowserToolbar::readerAvailableHintAlpha(int tabIndex) const {
    if (tabIndex < 0 || tabIndex != readerHintTab_ || tabIndex != selected || editing_ || overviewActive) return 0.f;
    if (tabIndex >= int(tabs.size()) || tabs[tabIndex].readerActive || !tabs[tabIndex].isWebPage()) return 0.f;
    constexpr float kFadeIn = 0.22f;
    constexpr float kHoldEnd = 2.05f;
    constexpr float kTotal = 2.35f;
    if (readerHintElapsed_ < 0.f || readerHintElapsed_ >= kTotal) return 0.f;
    if (reducedMotion_) return readerHintElapsed_ < kHoldEnd ? 1.f : 0.f;
    if (readerHintElapsed_ < kFadeIn) {
        const float t = clampf(readerHintElapsed_ / kFadeIn, 0.f, 1.f);
        const float inv = 1.f - t;
        return 1.f - inv * inv * inv;
    }
    if (readerHintElapsed_ <= kHoldEnd) return 1.f;
    const float t = clampf((readerHintElapsed_ - kHoldEnd) / (kTotal - kHoldEnd), 0.f, 1.f);
    return 1.f - (t * t * (3.f - 2.f * t));
}

bool BrowserToolbar::hasActiveAnimation() const {
    if (readerHintTab_ >= 0 || menu_.isAnimatingClose() || downloads.animating()) return true;
    if (customizing && !reducedMotion_) return true;
    if (dragging_ || reorderLift_.settling() || down_.part != Part::Empty || previewPressed_) return true;
    if (navigationTarget_ >= 0 && navigationTarget_ != navigationButtonCount()) return true;
    if (navigationReveal_.running() || forwardReveal_.running() || navigationOpacity_.running()) return true;
    const bool wantProfileNow = profileBadge.visible && !profileBadge.name.empty() && !privateMode && !overviewActive;
    if (profileTarget_ >= 0 && profileTarget_ != (wantProfileNow ? 1 : 0)) return true;
    const bool activeReaderNow = selected >= 0 && selected < int(tabs.size()) && tabs[selected].readerActive;
    const bool wantTranslateNow = (translateAvailable_ || translateActive_) &&
                                  !activeReaderNow && !overviewActive && !distractionControlActive_;
    if (translateTarget_ >= 0 && translateTarget_ != (wantTranslateNow ? 1 : 0)) return true;
    if (profileReveal_.running() || translateReveal_.running() || translateBusy_) return true;
    if (distractionMorph_.moving() ||
        std::fabs(distractionMorph_.value - (distractionControlActive_ ? 1.f : 0.f)) > 1e-3f) return true;
    if (!dropFromSlots_.empty() || departing_ >= 0) return true;
    if (loadProgressActive_ || loadProgressVisible_ || loadProgressWidth_.running() || loadProgressOpacity_.running())
        return true;
    if (editing_ && active_ && (wheelReleaseTime_ > 0.f ||
                                addressScroll_.isAnimatingRubberBand() ||
                                addressScroll_.isAnimatingKeyboardScroll() ||
                                addressScroll_.isOverscrolling()))
        return true;
    if (!reducedMotion_ && (editing_ ? addressSlide_.elapsed < AddressSlide::duration : addressSlide_.elapsed > 0))
        return true;
    if (downloadWasActive_ || downloadBounceElapsed_ < .36f ||
        (downloadRingOpacity_ > .005f && downloadRingOpacity_ < .995f))
        return true;
    if (pendingPreview_ >= 0 || (previewTab_ >= 0 && (previewGlide_ < .15f - 1e-4f || previewExit_ > 0.f)))
        return true;
    if (active_ && !editing_ && down_.part == Part::Empty && hover_.part != Part::Empty &&
        toolTipDelay >= 0.f && dwell_ < toolTipDelay)
        return true;
    if (externalDropIndex_ >= 0 && externalDropSlots_ != externalDropTargets_) return true;
    if (std::abs(externalDropGhostMorph_ - (externalDropGhostActive_ ? 1.f : 0.f)) > 1e-4f) return true;
    if (std::abs(externalDropHideMorph_ - (externalDropHidden_ ? 1.f : 0.f)) > 1e-4f) return true;
    if (lights.visible && lightGlyphs_ > 1e-4f && lightGlyphs_ < 1.f - 1e-4f) return true;
    for (const auto* g : {&side_, &profile_, &nav_, &extensions, &leftTools_, &tools_, &privacy_}) {
        if (g->isAnimating()) return true;
    }
    return false;
}

double BrowserToolbar::nextIdleWakeSeconds(float currentTime) const {
    (void)currentTime;
    if (nativeCaret_.visible) return 0.0;
    if (editing_ && active_ && edit_.canEdit() && !edit_.hasSelection()) {
        const float sinceEdit = std::max(0.f, time_ - edit_.lastEditTime);
        const float phase = std::fmod(sinceEdit, 1.f);
        return (phase < .55f ? (.55f - phase) : (1.f - phase)) + .012f;
    }
    return 0.0;
}

void BrowserToolbar::tick(float dt) {
    bool reflow = false;
    for (auto& surface : surfaces_) {
        if (surface.travel.remaining <= 0) continue;
        surface.travel.tick(dt, reducedMotion_);
        reflow = true;
    }
    if (reflow) layout(width_, height_);
    customizeTime_ = customizing && !reducedMotion_ ? std::fmod(customizeTime_ + dt, .72f) : 0.f;
    time_ += dt;
    // History callbacks can arrive between paints. Start the glide on the
    // next tick so long-press hit testing never waits for a redraw.
    if (navigationTarget_ >= 0 && navigationTarget_ != navigationButtonCount())
        layout(width_, height_);
    if (navigationReveal_.running() || forwardReveal_.running() || navigationOpacity_.running()) {
        navigationReveal_.tick(dt);
        forwardReveal_.tick(dt);
        navigationOpacity_.tick(dt);
        layout(width_, height_);
    }
    if (profileReveal_.running()) {
        profileReveal_.tick(dt);
        layout(width_, height_);
    }
    const bool activeReaderNow = selected >= 0 && selected < int(tabs.size()) && tabs[selected].readerActive;
    const int trTarget = ((translateAvailable_ || translateActive_) &&
                          !activeReaderNow && !overviewActive && !distractionControlActive_) ? 1 : 0;
    if (translateTarget_ != trTarget) {
        const bool snapTr = translateTarget_ < 0 || reducedMotion_ || activeReaderNow;
        translateReveal_.animateTo(float(trTarget), {.22f, Animation::timingCurve(.16f, 1.f, .30f, 1.f)}, snapTr);
        translateTarget_ = trTarget;
    }
    if (translateReveal_.running()) translateReveal_.tick(dt);
    const float distTarget = distractionControlActive_ ? 1.f : 0.f;
    if (reducedMotion_) {
        distractionMorph_.snap(distTarget);
    } else if (distractionMorph_.moving() || std::fabs(distractionMorph_.value - distTarget) > 0.001f) {
        distractionMorph_.target = distTarget;
        distractionMorph_.step(dt);
        if (std::fabs(distractionMorph_.value - distTarget) < 0.001f &&
            std::fabs(distractionMorph_.velocity) < 0.002f) {
            distractionMorph_.snap(distTarget);
        }
    }
    if (editing_ && active_ && addressPanelHeight > 0) {
        syncAddressScroll(addressPanel());
        if (wheelReleaseTime_ > 0 && time_ >= wheelReleaseTime_) {
            auto release = InputEvent::signal(InputEvent::Scroll);
            release.phase = ScrollPhase::Ended;
            addressScroll_.handle(release, wheelReleaseTime_);
            wheelReleaseTime_ = 0;
        }
        addressScroll_.stepAnimation(time_);
    }
    if (!dropFromSlots_.empty()) {
        dropElapsed_ += dt;
        if (dropElapsed_ >= dropDuration_) dropFromSlots_.clear();
    }
    reorderLift_.tick(dt, dragging_ || !dropFromSlots_.empty());
    stepLoadingProgress(dt);
    if (readerHintTab_ >= 0) {
        if (readerHintTab_ != selected || editing_ || overviewActive ||
            readerHintTab_ >= int(tabs.size()) || tabs[readerHintTab_].readerActive) {
            clearReaderAvailableHint();
        } else {
            readerHintElapsed_ += dt;
            if (readerHintElapsed_ >= 2.35f) clearReaderAvailableHint();
        }
    }
    if (departing_ >= 0) {
        switchTime_ += dt;
        if (switchTime_ >= .246f || previousSlots_.size() != size_t(visible_)) departing_ = -1;
    }
    menu_.tick(dt);
    if (!menu_.isOpen()) recentMenu_ = false;
    downloads.tick(dt, reducedMotion_);
    auto previousHover = hover_;
    hover_ = (!active_ || menu_.isOpen() || downloads.isOpen()) ? Hit{} : hit(mouse_);
    updateTabPreview(dt);

    if (editing_ || addressSlide_.elapsed > .005f)
        dwell_ = 0;
    else if (previousHover == hover_ && down_.part == Part::Empty && active_)
        dwell_ += dt;
    else if (previousHover.part == Part::Tab && previousHover.i != selected &&
             hover_.part == Part::Tab && dwell_ >= toolTipDelay)
        dwell_ = std::max(0.f, toolTipDelay - .04f);
    else
        dwell_ = 0;
    if (down_.part != Part::Empty && !dragging_ && hold_ < longPressDelay) {
        const float previousHold = hold_;
        hold_ += dt;
        const bool crossedDeadline = previousHold < longPressDelay && hold_ >= longPressDelay;
        const auto* group = actionGroupFor(down_.part);
        if (crossedDeadline && down_.part == Part::Page && !pagePressConsumed_ &&
            down_.i == selected && hit(mouse_) == down_ && onReaderHold) {
            // Capture the release even if Reader moves the button to the other end of the field.
            if (onReaderHold()) cancelPagePress();
        } else if (crossedDeadline && group && group->cell(down_.i).inset(-4).contains(mouse_)) {
            if (actionItem(down_) == CustomToolbarItem::newTab) {
                cancel();
                openRecent();
            } else if (down_.part == Part::Nav && openHistory(down_, false, true)) {
                cancel();
            }
        }
    }
    updateButtonTracking(dt);
    // Swift DownloadAnimationController: track radial progress ring + 0.36s completion bounce.
    {
        bool unknown = false;
        const float prog = downloads.activeProgress(unknown);
        const bool activeDl = prog >= 0.f;
        downloadUnknownSize_ = activeDl && unknown;
        if (downloadWasActive_ && !activeDl) triggerDownloadBounce();
        downloadWasActive_ = activeDl;
        const float targetOpacity = activeDl ? 1.f : 0.f;
        const float rate = reducedMotion_ ? 1.f : (1.f - std::exp(-(activeDl ? 18.f : 12.f) * std::min(dt, .1f)));
        downloadRingOpacity_ += (targetOpacity - downloadRingOpacity_) * rate;
        if (std::abs(downloadRingOpacity_ - targetOpacity) < .005f) downloadRingOpacity_ = targetOpacity;
        if (activeDl) {
            const float tp = unknown ? .25f : std::max(.001f, prog);
            const float pr = reducedMotion_ ? 1.f : (1.f - std::exp(-16.f * std::min(dt, .1f)));
            downloadRingProgress_ += (tp - downloadRingProgress_) * pr;
            if (unknown && !reducedMotion_) {
                downloadSpinAngle_ += (2.f * 3.14159265f / 1.2f) * dt;
                if (downloadSpinAngle_ > 6.2831853f) downloadSpinAngle_ -= 6.2831853f;
            } else {
                downloadSpinAngle_ = 0.f;
            }
        } else if (downloadRingOpacity_ <= .005f) {
            downloadRingProgress_ = 0.f;
            downloadSpinAngle_ = 0.f;
        }
        if (downloadBounceElapsed_ < .36f)
            downloadBounceElapsed_ = std::min(.36f, downloadBounceElapsed_ + dt);
    }
    const bool menuOnTab = menu_.isOpen() &&
        (menuTrigger_.part == Part::Tab || menuTrigger_.part == Part::Close ||
         menuTrigger_.part == Part::Page || menuTrigger_.part == Part::Reload ||
         menuTrigger_.part == Part::Audio || menuTrigger_.part == Part::DistractionBadge ||
         menuTrigger_.part == Part::Translate);
    if (menuOnTab && !dragging_ && departing_ < 0 && menuTrigger_.i >= 0 && menuTrigger_.i < int(tabs.size())) {
        hoveredTab_ = menuTrigger_.i;
    } else if (!dragging_ && departing_ < 0 && down_.part == Part::Tab && down_.i >= 0 && down_.i < int(tabs.size())) {
        hoveredTab_ = down_.i;
    } else {
        const bool overTab = hover_.part == Part::Tab || hover_.part == Part::Editor || hover_.part == Part::Close ||
                             hover_.part == Part::Page || hover_.part == Part::Reload || hover_.part == Part::Audio ||
                             hover_.part == Part::DistractionBadge || hover_.part == Part::Translate;
        hoveredTab_ = overTab && !dragging_ && departing_ < 0 && !menu_.isOpen() && !downloads.isOpen() ? hover_.i : -1;
    }
    actionsVisible_ = hoveredTab_ == selected;
    if (reducedMotion_) {
        addressSlide_.elapsed = editing_ ? AddressSlide::duration : 0.f;
    } else {
        addressSlide_.tick(dt * (AddressSlide::duration / addressEditDuration), editing_);
    }
    if (externalDropIndex_ >= 0 && externalDropSlots_.size() == externalDropTargets_.size()) {
        const float follow = reducedMotion_ ? 1.f : (1.f - std::exp(-18.f * std::min(dt, .1f)));
        for (size_t j = 0; j < externalDropSlots_.size(); ++j) {
            auto& cur = externalDropSlots_[j];
            const auto& dst = externalDropTargets_[j];
            auto step = [&](float a, float b) { return std::abs(a - b) < .15f ? b : lerpf(a, b, follow); };
            cur = {step(cur.x, dst.x), step(cur.y, dst.y), step(cur.w, dst.w), step(cur.h, dst.h)};
        }
    }
    if (externalDropGhostActive_) {
        externalDropGhostMorph_ = reducedMotion_ ? 1.f : clampf(externalDropGhostMorph_ + dt / .14f, 0.f, 1.f);
    } else if (externalDropGhostMorph_ > 0.f) {
        externalDropGhostMorph_ = reducedMotion_ ? 0.f : clampf(externalDropGhostMorph_ - dt / .14f, 0.f, 1.f);
    }
    if (externalDropHidden_) {
        externalDropHideMorph_ = reducedMotion_ ? 1.f : clampf(externalDropHideMorph_ + dt / .12f, 0.f, 1.f);
    } else if (externalDropHideMorph_ > 0.f) {
        externalDropHideMorph_ = reducedMotion_ ? 0.f : clampf(externalDropHideMorph_ - dt / .12f, 0.f, 1.f);
    }
    if (!dragging_) return;
    if (reducedMotion_) {
        dragMorphElapsed_ = transition.duration;
        drag_.elapsed = drag_.preview ? 1.f : 0.f;
    } else {
        dragMorphElapsed_ = std::min(transition.duration, dragMorphElapsed_ + dt);
        drag_.tick(dt);
    }
    if (tabs.size() > size_t(visible_) && !drag_.outside && visible_ > 1) {
        const float edgeZone = 18.f;
        const bool pullLeft = mouse_.x <= track_.x + edgeZone && first_ > 0 && (down_.i - (first_ - 1)) < visible_;
        const bool pullRight = mouse_.x >= track_.right() - edgeZone &&
                               first_ + visible_ < int(tabs.size()) && down_.i >= first_ + 1;
        if (pullLeft || pullRight) {
            dragEdgeScrollAccum_ += dt;
            if (dragEdgeScrollAccum_ >= .09f) {
                dragEdgeScrollAccum_ = 0.f;
                first_ += pullLeft ? -1 : 1;
                layout(width_, height_);
                dragVelocities_.assign(visible_, 0.f);
                dragSlots_ = reorderSlots_;
                for (int j = 0; j < visible_; ++j)
                    dragStartWidths_[j] = reorderSlots_[j].w;
                dragMorphElapsed_ = transition.duration;
                updateDrag();
            }
        } else {
            dragEdgeScrollAccum_ = 0.f;
        }
    }
    dragHomeRect_ = transition.interpolate(dragPreHome_, dragTargetHome_, dragMorphElapsed_);
    const int from = down_.i - first_, to = target_ - first_;
    if (from < 0 || from >= visible_ || to < 0 || to >= visible_ ||
        dragSlots_.size() != slots_.size() || reorderSlots_.size() != slots_.size()) return;
    const float morphU = transition.duration > 0.f ? clampf(dragMorphElapsed_ / transition.duration, 0.f, 1.f) : 1.f;
    const float morphT = reducedMotion_ ? 1.f : (transition.curve ? transition.curve(morphU) : morphU);
    for (int j = 0; j < visible_; ++j) {
        if (j == from) continue;
        const auto slot = reorderSlots_[j];
        dragSlots_[j].w = lerpf(dragStartWidths_[j], slot.w, morphT);
        dragSlots_[j].y = slot.y;
        dragSlots_[j].h = slot.h;
    }
    // Reflow the same sequence for both modes. A tear-off removes the
    // placeholder and centers the remaining tabs inside the original track.
    std::vector<int> order;
    order.reserve(visible_);
    for (int j = 0; j < visible_; ++j)
        if (j != from) order.push_back(j);
    if (!drag_.outside) order.insert(order.begin() + to, from);
    auto gapAfter = [&](size_t pos) {
        if (pos + 1 == order.size() || tabs[first_ + order[pos+1]].pinned) return 0.f;
        return tabs[first_ + order[pos]].pinned ? Metrics::kTabPinnedGroupGap : Metrics::kTabInterGap;
    };
    Rect targetTrack = track_;
    if (drag_.outside && !order.empty()) {
        float span = 0;
        for (size_t p = 0; p < order.size(); ++p)
            span += dragSlots_[order[p]].w + gapAfter(p);
        targetTrack = {track_.center().x - span * .5f, track_.y, span, track_.h};
    }
    const float follow = reducedMotion_ ? 1.f : (1.f - std::exp(-22.f * dt));
    float cursor = drag_.outside ? targetTrack.x : reorderSlots_.front().x;
    for (size_t p = 0; p < order.size(); ++p) {
        const int j = order[p];
        if (j != from)
            Metrics::stepTabPosition(dragSlots_[j].x, dragVelocities_[j], cursor, dt, reducedMotion_);
        cursor += (j == from ? dragHomeRect_.w : dragSlots_[j].w) + gapAfter(p);
    }
    if (dragTrack_.w <= 0.f) dragTrack_ = track_;
    dragTrack_.x = lerpf(dragTrack_.x, targetTrack.x, follow);
    dragTrack_.y = targetTrack.y;
    dragTrack_.w = lerpf(dragTrack_.w, targetTrack.w, follow);
    dragTrack_.h = targetTrack.h;
}

void BrowserToolbar::updateButtonTracking(float dt) {
    if (lights.visible) {
        const Rect group{lights.offsetX, lights.offsetY, 2 * lights.spacing + lights.diameter, lights.diameter};
        const bool inside = group.inset(lightGlyphs_ > 0 ? -10.f : -5.f).contains(mouse_) &&
                            !menu_.isOpen() && !downloads.isOpen();
        auto approach = [&](float& value, bool on) {
            const float target = on ? 1.f : 0.f;
            const float step = dt / (on ? .09f : .15f);
            if (reducedMotion_ || !active_) value = target;
            else value += clampf(target - value, -step, step);
        };
        approach(lightGlyphs_, inside);
    }
    const auto* pressedGroup = actionGroupFor(down_.part);
    const bool tracksMenu = down_.part == Part::Nav || actionItem(down_) == CustomToolbarItem::newTab;
    const auto trigger = popupTrigger();
    auto group = [&](ToolbarGroup &g, Part part) {
        const int pressed = down_.part == part ? down_.i : -1;
        int i = down_.part == Part::Empty && hover_.part == part ? hover_.i : -1;
        if (&g == pressedGroup && pressed >= 0 && pressed < int(g.buttons.size()) && g.buttons[pressed].enabled) {
            const Rect bounds = g.hitBounds(pressed).inset(tracksMenu && hold_ < longPressDelay ? -4.f : 0.f);
            if (bounds.contains(mouse_)) i = pressed;
        }
        if (part == trigger.part) {
            g.tick(dt, trigger.i, trigger.i, {}, reducedMotion_);
        } else
            g.tick(dt, i, pressed, mouse_, reducedMotion_);
    };
    group(side_, Part::Side);
    group(profile_, Part::Profile);
    group(nav_, Part::Nav);
    group(extensions, Part::Extension);
    group(leftTools_, Part::LeftTools);
    group(tools_, Part::Tools);
    group(privacy_, Part::Privacy);
}

void BrowserToolbar::triggerDownloadBounce() {
    if (!reducedMotion_) downloadBounceElapsed_ = 0.f;
}

void BrowserToolbar::drawDownloadsProgressRing(const ElementContext &c, DrawList &out) const {
    if (downloadRingOpacity_ <= .005f || draggedItem == CustomToolbarItem::downloads) return;
    const auto hit = actionHit(CustomToolbarItem::downloads);
    const auto *group = actionGroupFor(hit.part);
    if (!group || hit.i < 0 || hit.i >= int(group->buttons.size())) return;
    const Rect cell = group->cell(hit.i);
    if (cell.w <= 1.f) return;
    // Match Swift DownloadAnimationController: 16pt ring (7.1pt radius, 1.5pt stroke),
    // accent track at 32%, solid accent progress arc clockwise from 12 o'clock.
    Vec2 center = cell.center() + group->buttons[hit.i].opticalOffset;
    float bounceScale = 1.f;
    if (downloadBounceElapsed_ < .36f) {
        constexpr float tVals[5] = {0.f, .30f, .62f, .84f, 1.f};
        constexpr float sVals[5] = {1.f, 1.14f, .94f, 1.03f, 1.f};
        const float u = clampf(downloadBounceElapsed_ / .36f, 0.f, 1.f);
        for (int k = 0; k < 4; ++k) {
            if (u <= tVals[k + 1]) {
                float f = (u - tVals[k]) / std::max(.001f, tVals[k + 1] - tVals[k]);
                f = f * f * (3.f - 2.f * f);
                bounceScale = lerpf(sVals[k], sVals[k + 1], f);
                break;
            }
        }
    }
    const float radius = 7.1f * bounceScale;
    const float stroke = 1.5f;
    const float dotR = stroke * .5f;
    const float twoPi = 6.2831853f;
    const float start = -1.5707963f + downloadSpinAngle_;
    const Vec4 accent = themeFor(c).accentBlue;
    Vec4 trackCol = accent;
    trackCol.w *= .32f * downloadRingOpacity_;
    Vec4 arcCol = accent;
    arcCol.w *= downloadRingOpacity_;
    constexpr int segs = 48;
    for (int s = 0; s < segs; ++s) {
        const float a = -1.5707963f + twoPi * (float(s) / float(segs));
        const Vec2 p{center.x + std::cos(a) * radius, center.y + std::sin(a) * radius};
        out.uiMainRects.push_back(makeRectCmd(c, {p.x - dotR, p.y - dotR, stroke, stroke}, dotR, trackCol));
    }
    const int arcSegs = std::max(1, int(std::ceil(float(segs) * clampf(downloadRingProgress_, .001f, 1.f))));
    for (int s = 0; s <= arcSegs; ++s) {
        const float frac = float(s) / float(arcSegs);
        const float a = start + twoPi * clampf(downloadRingProgress_, .001f, 1.f) * frac;
        const Vec2 p{center.x + std::cos(a) * radius, center.y + std::sin(a) * radius};
        out.uiMainRects.push_back(makeRectCmd(c, {p.x - dotR, p.y - dotR, stroke, stroke}, dotR, arcCol));
    }
}

namespace {
void applyPrivatePillSurface(const ElementContext &toolbarTheme, DrawList &out, size_t firstGlass, size_t firstRect) {
    const Vec4 tint = toolbarTheme.darkMode
        ? Vec4::rgba(.32f, .32f, .345f, .94f)
        : Vec4::rgba(.355f, .355f, .370f, .94f);
    if (out.glassMain.size() > firstGlass) {
        auto &g = out.glassMain.back();
        g.darkMode = 1u;
        g.faceBlack = .18f;
        g.faceWhite = .42f;
        g.maxLuma = .37f;
        g.fillColor = Vec4::rgba(tint.x, tint.y, tint.z, clampf(.88f * toolbarTheme.optFillAlpha, 0.f, .96f));
        g.tintColor = Vec4::rgba(tint.x, tint.y, tint.z, .22f);
        g.rimHighlightAmount = (toolbarTheme.darkMode ? .24f : .18f) * toolbarTheme.optRim;
        g.hdrRestingExposure = 1.f;
        g.hdrMaxHeadroom = 1.f;
        g.hdrRestingRimStrength = 0.f;
        g.hdrRestingSheenOpacity = 0.f;
    } else if (out.uiMainRects.size() > firstRect) {
        auto &rc = out.uiMainRects.back();
        rc.fillColor = tint;
        rc.borderColor = Vec4::rgba(1.f, 1.f, 1.f, .16f);
        rc.borderWidth = .75f;
    }
}
} // namespace

void BrowserToolbar::drawButtonPress(const ElementContext&, DrawList&, Hit, Vec2) const {}

static void drawReaderCap(const ElementContext& c, DrawList& out, Rect pill, float pageX, bool hot, float alpha) {
    // Reader replaces the Page button in place, including its popover anchor.
    const bool leading = pageX < pill.center().x;
    const Rect inner = pill.inset(leading ? 1.f : std::max(1.f, (pill.h - 30.f) * .5f));
    const float capW = std::min(leading ? 33.f : 29.f, inner.w * 0.35f);
    if (capW <= 4.f || inner.h <= 4.f) return;
    const float capLeft = leading ? inner.x : inner.right() - capW;
    const Vec4 capFill = c.darkMode
        ? Vec4::hex(0x636366, (hot ? .96f : .84f) * alpha)
        : Vec4::hex(0x7c7c80, (hot ? .96f : .88f) * alpha);
    auto capCmd = makeRectCmd(c, inner, inner.h * 0.5f, capFill);
    capCmd.clipRect = {capLeft, inner.y, capW + 0.5f, inner.h};
    out.uiMainRects.push_back(capCmd);
    const float gx = leading ? pageX : capLeft + capW * 0.46f;
    const float gy = inner.center().y;
    const Vec4 pageFill = Vec4::hex(0xffffff, alpha);
    const Vec4 lineFill = c.darkMode ? Vec4::hex(0x636366, alpha) : Vec4::hex(0x7c7c80, alpha);
    out.uiMainRects.push_back(makeRectCmd(c, {gx - 5.25f, gy - 6.5f, 10.5f, 13.f}, 2.2f, pageFill));
    out.uiMainRects.push_back(makeRectCmd(c, {gx - 3.0f, gy - 3.3f, 6.0f, 1.15f}, 0.55f, lineFill));
    out.uiMainRects.push_back(makeRectCmd(c, {gx - 3.0f, gy - 0.9f, 6.0f, 1.15f}, 0.55f, lineFill));
    out.uiMainRects.push_back(makeRectCmd(c, {gx - 3.0f, gy + 1.5f, 3.3f, 1.15f}, 0.55f, lineFill));
}

static void drawReaderOutlineGlyph(const ElementContext& c, DrawList& out, Vec2 center, Vec4 ink) {
    if (ink.w <= 0.005f) return;
    out.uiMainRects.push_back(makeRectCmd(c, {center.x - 5.25f, center.y - 6.5f, 10.5f, 13.f}, 2.2f, {}, ink, 1.25f));
    out.uiMainRects.push_back(makeRectCmd(c, {center.x - 2.9f, center.y - 3.1f, 5.8f, 1.0f}, 0.5f, ink));
    out.uiMainRects.push_back(makeRectCmd(c, {center.x - 2.9f, center.y - 0.7f, 5.8f, 1.0f}, 0.5f, ink));
    out.uiMainRects.push_back(makeRectCmd(c, {center.x - 2.9f, center.y + 1.7f, 3.2f, 1.0f}, 0.5f, ink));
}

void BrowserToolbar::drawTab(const ElementContext &c, DrawList &out, Renderer &renderer, int i, Rect r, bool moving,
                             bool current) {
    const auto &tab = tabs[i];
    const bool file = tab.address.starts_with("file://");
    const bool privateCurrent = privateMode && current;
    bool dark = c.darkMode;
    float over = departing_ < 0 && i == hoveredTab_ ? 1.f : 0.f;
    float alpha = c.windowActive || current ? 1.f : .72f;
    float cy = r.center().y;
    if (!moving && !current && selection_.contains(i)) {
        out.uiMainRects.push_back(makeRectCmd(c, r.inset(3, 3), 15, toolbarInk(c, dark ? .15f : .10f),
                                              toolbarInk(c, dark ? .26f : .18f), 1));
    } else if (!moving && !current && over > .001f) {
        out.uiMainRects.push_back(makeRectCmd(c, r.inset(3, 3), 15, toolbarInk(c, .05f * over)));
    }
    if ((!current || moving) && (tab.pinned || r.w < compactTabLabelMinWidth)) {
        const float size = std::min(16.f, r.w - 2);
        Rect icon{r.center().x - size / 2, cy - size / 2, size, size};
        if (tab.favicon)
            drawToolbarArtwork(c, out, tab.favicon, icon, alpha, 0);
        else
            putTextCmd(c, out, tab.address.empty() ? "sf:star" : file ? "sf:safari" : "sf:globe", r.center().x, cy,
                       std::min(size, 13.f), regular, toolbarInk(c, .51f * alpha), 1);
        return;
    }
    const bool address = current && !moving && c.windowActive && i == selected;
    const bool editor = address && showAddressEditor(tab);
    const bool badge = current && !editor && !overviewActive && tab.isWebPage() && hiddenDistractingItemsCount_ > 0;
    const auto resting = controls(r, false, bool(tab.pageIndicator),badge);
    const auto ui = editor ? controls(r, true, bool(tab.pageIndicator)) : resting;
    bool disclosure = ui.disclosure;
    const bool translate = current && hasTranslateButton(r, editor);
    if (address) {
        drawButtonPress(c, out, {Part::Reload, i}, {ui.reload, cy});
        if (badge) drawButtonPress(c, out, {Part::DistractionBadge, i}, {distractionBadgeX(ui, bool(tab.pageIndicator)), cy});
        if (translate) drawButtonPress(c, out, {Part::Translate, i}, {translateButtonX(ui, bool(tab.pageIndicator), badge), cy});
    }
    if (tab.pageIndicator && !editor)
        drawButtonPress(c, out, {Part::Audio, i}, {current ? ui.indicator : r.right() - 15.f, cy});
    const bool pageHot = hover_ == Hit{Part::Page, i} || (menu_.isOpen() && menuTrigger_ == Hit{Part::Page, i});
    const bool reloadHot = hover_ == Hit{Part::Reload, i};
    const bool badgeHot = hover_ == Hit{Part::DistractionBadge, i} ||
                          (menu_.isOpen() && menuTrigger_ == Hit{Part::DistractionBadge, i});
    const bool translateHot = hover_ == Hit{Part::Translate, i} ||
                              (menu_.isOpen() && menuTrigger_ == Hit{Part::Translate, i});
    const float hintAlpha = current && !editor ? readerAvailableHintAlpha(i) : 0.f;
    auto pageIcon = [&](float opacity) {
        if (tab.readerActive && !editor) {
            drawReaderCap(c, out, r, ui.page, pageHot, alpha);
            return;
        }
        const float boosted = pageHot ? (privateCurrent ? .98f : (dark ? 1.f : std::max(opacity, .82f))) : opacity;
        const float effAlpha = alpha * boosted;
        if (hintAlpha < 0.995f)
            drawPageMenuGlyph(c, out, {ui.page, cy}, effAlpha * (1.f - hintAlpha));
        if (hintAlpha > 0.005f)
            drawReaderOutlineGlyph(c, out, {ui.page, cy}, toolbarInk(c, effAlpha * hintAlpha));
    };
    const bool start = (current && overviewActive) || tab.address.empty() || tab.address.starts_with("safarium://");
    if (current && start && !c.windowActive) {
        const auto prompt = fitToolbarLabel(renderer, addressPrompt, r.w - 42);
        const float w = renderer.measureTextWidth(prompt, 13, regular);
        float x = std::max(r.x + 13, r.center().x - (w + 21) * .5f);
        const float promptAlpha = privateCurrent ? .76f : .50f;
        putTextCmd(c, out, "sf:magnifyingglass", x + 6, cy, 12, regular, toolbarInk(c, promptAlpha), 1);
        const auto first = out.texts.size();
        putTextCmd(c, out, prompt, x + 19, cy - .5f, 13, regular, toolbarInk(c, promptAlpha), 0, 1,
                   {r.x + 10, r.y, r.w - 20, r.h});
        styleAddressPrompt(renderer, out, first);
        return;
    }
    bool page = current && !start;
    std::string label = current ? (overviewActive ? addressPrompt : displayAddress(tab)) : tab.title;
    if (current && !overviewActive && tab.address.starts_with("chrome-extension://") && !tab.title.empty()) label = tab.title;
    const bool hasAccessory = bool(tab.pageIndicator) || badge || translate;
    auto layout = layoutTabLabel(renderer, r, label, current, !start, i == first_, current && !editor && hasAccessory,
                                 selected > first_ && selected + 1 < first_ + visible_, hasAccessory,
                                 address ? addressProgress() : 0);
    if (layout.icon.w == 0) return;
    if (page && !editor && (translate || badge)) {
        // The generic tab label reserves one indicator. Fit the whole
        // favicon + domain group against the actual accessory cluster.
        const float gap = layout.titleX - layout.icon.x;
        layout.right = ui.trailing;
        const float left = std::max(layout.left, r.x + 10.f);
        layout.label = fitToolbarLabel(renderer, label, layout.right - left - gap - 1.5f);
        const float width = renderer.measureTextWidth(layout.label, 13, FontWeight::Regular);
        layout.icon.x = clampf(r.center().x - (gap + width) * .5f, left,
                               std::max(left, layout.right - gap - width - 1.5f));
        layout.titleX = layout.icon.x + gap;
        layout.shared = layout.icon.x < ui.close + 8.f;
        layout.closeX = layout.shared ? layout.icon.center().x : ui.close;
    }
    // An overflowing address starts at a fixed inset. The fitted prefix
    // varies by a glyph as the window resizes and must not move the icon.
    if (page && !editor && !moving && layout.label != label && r.w >= 190.f) {
        layout.icon.x = r.x + 10.5f;
        layout.titleX = r.x + (file ? 29.f : 31.f);
        layout.shared = true;
        layout.closeX = layout.icon.center().x;
    }
    const auto fullAddress = page && !editor && !moving ? std::move(label) : std::string{};
    label = std::move(layout.label);
    auto icon = layout.icon;
    float titleX = layout.titleX, left = layout.left, right = layout.right;
    const bool searchReflected = page && !reflectedSearchQuery(tab).empty();
    if (editor) {
        const bool typedAway = !addressCompletion.suffix.empty() || bool(addressCompletion.iconOverride) ||
                               !addressCompletion.symbolOverride.empty() || edit_.text != editableAddressForTab(tab);
        const bool empty = start || typedAway;
        const bool closable = !overviewActive && tabs.size() > 1 && !tab.pinned;
        const float hot = clampf(over, 0, 1);
        const float reveal = closable ? hot : 0.f;
        const float start = titleX + 2;
        const float reloadX = ui.reload;
        const float end = empty ? r.right() - 14 : ui.trailing;
        // Exchanging the site icon for Close must not shift the selection,
        // caret, or horizontal scroll position.
        if (reveal < 1) {
            if (addressCompletion.iconOverride)
                drawToolbarArtwork(c, out, addressCompletion.iconOverride, icon, 1, privateCurrent ? 1.f : 0.f);
            else if (!addressCompletion.symbolOverride.empty())
                putTextCmd(c, out, addressCompletion.symbolOverride, icon.center().x, cy - .5f, 13,
                           regular, toolbarInk(c, privateCurrent ? .76f : .51f), 1);
            else if (tab.favicon && !empty && !searchReflected)
                drawToolbarArtwork(c, out, tab.favicon, icon, 1, privateCurrent ? 1.f : 0.f);
            else
                putTextCmd(c, out, (empty || searchReflected) ? "sf:magnifyingglass" : file ? "sf:safari" : "sf:globe",
                           icon.center().x, (empty || searchReflected) ? cy : cy - .5f, 13.f,
                           regular, toolbarInk(c, privateCurrent ? .76f : .51f), 1);
        }
        if (reveal > .001f) drawTabClose(c, out, {ui.close, cy}, down_ == Hit{Part::Close, i} && hover_ == down_,
                                         hover_ == Hit{Part::Close, i});
        if (!empty) {
            pageIcon(privateCurrent ? .74f : (dark && (c.windowActive || c.blackBackdrop) ? .82f : disclosure ? .51f : .41f));
            if (pageLoading) putTextCmd(c,out,"sf:xmark",reloadX,cy,13,FontWeight::Regular,toolbarInk(c,reloadHot ? .96f : .74f),1);
            else if (hot > .001f) drawReloadGlyph(c, out, {reloadX, cy}, reloadHot ? (privateCurrent ? .96f : .88f) : hot * (privateCurrent ? .74f : .52f));
        }
        drawAddressEditor(c, out, renderer, {start, r.y, end - start, r.h}, label);
        return;
    }
    // Hover controls must not replace the favicon or truncate the lifted label.
    if (moving) over = 0;
    bool close = !overviewActive && tabs.size() > 1 && !tab.pinned && over > .02f;
    bool reload = page && !tab.readerActive && (over > .1f || pageLoading);
    if (page) {
        if (reload) {
            if (pageLoading) putTextCmd(c,out,"sf:xmark",ui.reload,cy,13,FontWeight::Regular,toolbarInk(c,(reloadHot ? .96f : .74f)*alpha),1);
            else drawReloadGlyph(c, out, {ui.reload, cy}, alpha * (reloadHot ? (privateCurrent ? .96f : .88f) : over * (privateCurrent ? .74f : .56f)));
        }
        if ((disclosure || r.w >= 112.f) && tab.pageIndicator)
            tab.pageIndicator(c, out, {ui.indicator - 9, cy - 9, 18, 18}, 1);
        if (badge) {
            auto bc = themeFor(c).accentBlue;
            if (badgeHot) { bc.x *= .78f; bc.y *= .78f; bc.z *= .78f; }
            putTextCmd(c,out,"sf:eye.slash",distractionBadgeX(ui,bool(tab.pageIndicator)),cy,
                       13.f,FontWeight::Medium,bc,1);
        }
        if (translate) {
            const float trAlpha = clampf(translateReveal_.value(), 0.f, 1.f);
            if (trAlpha > 0.01f) {
                const float tx = translateButtonX(ui, bool(tab.pageIndicator), badge);
                const float pulse = translateBusy_ ? (0.55f + 0.35f * std::sin(time_ * 6.5f)) : 1.f;
                Vec4 tc = translateActive_ ? themeFor(c).accentBlue
                        : toolbarInk(c, (translateHot ? (privateCurrent ? .98f : (dark ? 1.f : .84f))
                                                      : (privateCurrent ? .74f : (dark && (c.windowActive || c.blackBackdrop) ? .82f : .56f))) * alpha);
                if (translateActive_ && translateHot) { tc.x *= .82f; tc.y *= .82f; tc.z *= .82f; }
                tc.w *= pulse * trAlpha;
                putTextCmd(c, out, "sf:translate", tx, cy, 12.2f, FontWeight::Regular, tc, 1);
            }
        }
        pageIcon(privateCurrent ? .74f : (dark && (c.windowActive || c.blackBackdrop) ? .82f : disclosure ? .51f : .41f));
    }
    bool shared = layout.shared;
    float closeX = layout.closeX;
    if (!moving && departing_ < 0) closeOffsets_[i] = closeX - r.x;
    if (close) {
        drawTabClose(c, out, {closeX, cy}, down_ == Hit{Part::Close, i} && hover_ == down_,
                     hover_ == Hit{Part::Close, i});
    }
    const bool narrowAudio = !current && !overviewActive && tab.pageIndicator && (tab.pinned || r.w < 54.f) && !(close && r.w < 52.f);
    if (!close || !shared) {
        const float iconAlpha = alpha * (1.f - hintAlpha);
        if (iconAlpha > 0.005f) {
            if (narrowAudio)
                tab.pageIndicator(c, out, {icon.center().x - 9.f, cy - 9.f, 18.f, 18.f}, iconAlpha);
            else if (tab.favicon && !(current && (start || searchReflected)))
                drawToolbarArtwork(c, out, tab.favicon, icon, iconAlpha, dark && current ? 1.f : 0.f);
            else
                putTextCmd(c, out, (start || (current && searchReflected)) ? (current ? "sf:magnifyingglass" : "sf:star") : file ? "sf:safari" : "sf:globe",
                           icon.center().x + (tab.address.empty() ? 1.f : 0.f), (current && (start || searchReflected)) ? cy : cy - .5f,
                           13.f, regular,
                           toolbarInk(c, privateCurrent ? .76f * (1.f - hintAlpha) : (tab.address.empty() ? .5f : .51f * iconAlpha)), 1);
        }
    }
    if (tab.readerActive) {
        right = std::min(right, r.right() - 40.f);
        label = fitToolbarLabel(renderer, label, right - titleX - 1.5f);
    } else if (reload && !badge && !translate) {
        right = std::min(right, ui.reload - 8);
        label = fitToolbarLabel(renderer, label, right - titleX - 1.5f);
    }
    if (!current && !overviewActive && tab.pageIndicator && !tab.pinned && r.w >= 54.f) {
        const float audioX = r.right() - 15.f;
        tab.pageIndicator(c, out, {audioX - 9.f, cy - 9.f, 18.f, 18.f}, alpha);
        right = std::min(right, audioX - 11.f);
        label = fitToolbarLabel(renderer, label, right - titleX - 1.5f);
    }
    if (hintAlpha < 0.995f) {
        const size_t beforeTxt = out.texts.size();
        if (!fullAddress.empty() && fullAddress != label)
            drawAddressLabel(c, out, renderer, fullAddress, titleX, cy, left, right);
        else
            drawTabLabel(c, out, label, titleX, cy, left, right, current);
        if (current && start) styleAddressPrompt(renderer, out, beforeTxt);
        if (hintAlpha > 0.005f) {
            for (size_t ti = beforeTxt; ti < out.texts.size(); ++ti) out.texts[ti].color.w *= (1.f - hintAlpha);
        }
    }
    if (hintAlpha > 0.005f) {
        const std::string hint = "Reader Available";
        const float hintLeft = close ? closeX + 12.f : r.x + 12.f;
        const float hintRight = std::min(right, ui.page - 14.f);
        const float hintW = renderer.measureTextWidth(hint, 13, FontWeight::Regular);
        const float hintX = clampf(r.center().x - hintW * 0.5f, hintLeft, std::max(hintLeft, hintRight - hintW));
        putTextCmd(c, out, hint, hintX, cy - .5f, 13, FontWeight::Regular,
                   toolbarInk(c, (privateCurrent ? .92f : .84f) * alpha * hintAlpha), 0, 1,
                   {hintLeft, r.y, std::max(0.f, hintRight - hintLeft), r.h});
    }
}

void BrowserToolbar::drawStandaloneAddress(const ElementContext &c, DrawList &out, Renderer &renderer) {
    const Rect r = tabRect(selected);
    if (r.w <= 1 || r.h <= 0) return;
    const auto& tab = tabs[selected];
    const bool editor = showAddressEditor(tab);
    const bool page = !overviewActive && !tab.address.empty() && !tab.address.starts_with("safarium://");
    const bool indicator = page && !editor && bool(tab.pageIndicator);
    const bool badge = page && !editor && tab.isWebPage() && hiddenDistractingItemsCount_ > 0;
    const bool reload = !tab.readerActive && (page || (!overviewActive && pageLoading));
    const float hintAlpha = !editor ? readerAvailableHintAlpha(selected) : 0.f;
    const float cy = r.center().y;
    const auto controls = this->controls(r, editor, indicator);
    const float hover = hoveredTab_ == selected && !editor ? 1.f : 0.f;
    // Standalone mode has a full-height interactive glass capsule, no recessed track.
    auto addressContext = selectedAddressContext(c, editor);
    if (privateMode) addressContext.darkMode = true;
    const auto firstGlass = out.glassMain.size();
    const auto firstRect = out.uiMainRects.size();
    GlassStyleOverride standaloneStyle;
    const bool standardPill = !privateMode && addressContext.windowActive && !c.custom;
    const bool frostedPill = standardPill && addressContext.frostedToolbar;
    const bool lightPill = standardPill && !addressContext.darkMode;
    if (standardPill) {
        standaloneStyle.fillColor = safarium::glassButtonWhiteTint(addressContext.darkMode);
    }
    if (frostedPill) {
        standaloneStyle.rimHighlightAmount = (addressContext.darkMode ? .22f : .095f) * addressContext.optRim;
        if (!addressContext.darkMode) {
            standaloneStyle.faceBlack = .07f;
            standaloneStyle.shadowAlpha = .012f * addressContext.optShadow;
        } else {
            standaloneStyle.faceBlack = .04f;
            standaloneStyle.faceWhite = .76f;
        }
    } else if (lightPill) {
        standaloneStyle.faceWhite = 1.05f;
        standaloneStyle.shadowAlpha = .012f * addressContext.optShadow;
    }
    drawToolbarSurface(addressContext, out, r, hover > 0, 0.f, standaloneStyle);
    if (out.glassMain.size() > firstGlass && !privateMode) {
        auto& glass = out.glassMain.back();
        if (frostedPill) {
            glass.toolbarSurface = 2;
            glass.shapes[0].hx += .5f;
            if (addressContext.darkMode) glass.tabContact = .68f;
        } else if (lightPill) {
            glass.shapes[0].hy += .08f;
        }
        if (editor && lightPill && glass.hdrDisplayHeadroom > 1.02f && glass.hdrMaxHeadroom > 1.f) {
            // Match the focused light pill PQ reference: 217.3 nits across the
            // center face and 260.3 nits on both specular horizontal lips.
            glass.faceWhite = 1.16f;
            glass.maxLuma = 1.f;
            glass.hdrRestingExposure = std::min(glass.hdrDisplayHeadroom, 260.3f / 203.f);
            glass.hdrRestingSheenOpacity = .26f;
            glass.hdrRestingRimStrength = .96f;
        }
    }
    if (!privateMode && !addressContext.windowActive && addressContext.darkMode && !c.custom && out.uiMainRects.size() > firstRect) {
        out.uiMainRects[firstRect].fillColor = Vec4::rgba(1.f, 1.f, 1.f, .10f);
        out.uiMainRects[firstRect].borderColor = Vec4::rgba(1.f, 1.f, 1.f, .16f);
    }
    if (privateMode) applyPrivatePillSurface(c, out, firstGlass, firstRect);
    drawLoadingProgress(addressContext, out, r);
    if (selection_.contains(selected))
        out.uiMainRects.push_back(makeRectCmd(c, r, 18, {}, toolbarInk(c, c.darkMode ? .36f : .26f), 1.5f));
    safarium::drawSafariAddressFocusRing(c, out, r, addressProgress());
    const float restingControlAlpha = privateMode ? .74f : (addressContext.darkMode && c.windowActive ? .82f : .51f);
    const float hotControlAlpha = privateMode ? .98f : (addressContext.darkMode ? 1.f : .84f);
    if (page) {
        if (indicator) drawButtonPress(addressContext, out, {Part::Audio, selected}, {controls.indicator, cy});
        if (badge) drawButtonPress(addressContext, out, {Part::DistractionBadge, selected}, {distractionBadgeX(controls, indicator), cy});
        const bool pageHot = hover_ == Hit{Part::Page, selected} || (menu_.isOpen() && menuTrigger_ == Hit{Part::Page, selected});
        const bool badgeHot = hover_ == Hit{Part::DistractionBadge, selected} ||
                              (menu_.isOpen() && menuTrigger_ == Hit{Part::DistractionBadge, selected});
        const float pageAlpha = pageHot ? hotControlAlpha : restingControlAlpha;
        if (tab.readerActive && !editor) {
            drawReaderCap(addressContext, out, r, controls.page, pageHot, 1.f);
        } else {
            if (hintAlpha < 0.995f)
                drawPageMenuGlyph(addressContext, out, {controls.page, cy}, pageAlpha * (1.f - hintAlpha));
            if (hintAlpha > 0.005f)
                drawReaderOutlineGlyph(addressContext, out, {controls.page, cy}, toolbarInk(addressContext, pageAlpha * hintAlpha));
        }
        if (indicator)
            tab.pageIndicator(addressContext, out, {controls.indicator - 9, cy - 9, 18, 18}, 1);
        if (badge) {
            auto bc = themeFor(addressContext).accentBlue;
            if (badgeHot) { bc.x *= .78f; bc.y *= .78f; bc.z *= .78f; }
            putTextCmd(addressContext,out,"sf:eye.slash",distractionBadgeX(controls,indicator),cy,
                       13.f,FontWeight::Medium,bc,1);
        }
    }
    const bool translate = page && hasTranslateButton(r, editor);
    if (reload) {
        const bool reloadHot = hover_ == Hit{Part::Reload, selected};
        drawButtonPress(addressContext, out, {Part::Reload, selected}, {controls.reload, cy});
        if (pageLoading) {
            putTextCmd(addressContext, out, "sf:xmark", controls.reload, cy, 13, FontWeight::Regular, toolbarInk(addressContext, reloadHot ? .96f : .74f), 1);
        } else {
            drawReloadGlyph(addressContext, out, {controls.reload, cy}, reloadHot ? hotControlAlpha : restingControlAlpha);
        }
    }
    if (translate) {
        const float trAlpha = clampf(translateReveal_.value(), 0.f, 1.f);
        if (trAlpha > 0.01f) {
            const float tx = translateButtonX(controls, indicator, badge);
            const bool translateHot = hover_ == Hit{Part::Translate, selected} ||
                                      (menu_.isOpen() && menuTrigger_ == Hit{Part::Translate, selected});
            drawButtonPress(addressContext, out, {Part::Translate, selected}, {tx, cy});
            const float pulse = translateBusy_ ? (0.55f + 0.35f * std::sin(time_ * 6.5f)) : 1.f;
            Vec4 tc = translateActive_ ? themeFor(addressContext).accentBlue
                    : toolbarInk(addressContext, translateHot ? hotControlAlpha : restingControlAlpha);
            if (translateActive_ && translateHot) { tc.x *= .82f; tc.y *= .82f; tc.z *= .82f; }
            tc.w *= pulse * trAlpha;
            putTextCmd(addressContext, out, "sf:translate", tx, cy, 12.2f, FontWeight::Regular, tc, 1);
        }
    }
    // Separate and Vertical omit the site favicon/globe from the address pill because the separate
    // tab strip or vertical rail already shows each tab's icon. Keep the leading icon on
    // Start Page / Tab Overview, when reflecting search terms, or when inline completion overrides it.
    const bool searchReflected = page && !reflectedSearchQuery(tab).empty();
    const bool hasCompletionIcon = editor && (bool(addressCompletion.iconOverride) || !addressCompletion.symbolOverride.empty());
    const bool showIcon = !page || searchReflected || hasCompletionIcon;
    const float pageEnd = tab.readerActive && !editor ? controls.leading : r.x + 34.f;
    const float left = page ? pageEnd + (indicator ? 24.f : 0.f) + (badge ? 24.f : 0.f) : r.x + 12.f;
    const float right = r.right() - (reload ? (translate ? 56.f : 34.f) : 12.f);
    const float available = right - left;
    const std::string title = (overviewActive || (!page && !c.windowActive)) ? addressPrompt :
        (tab.address.starts_with("chrome-extension://") && !tab.title.empty() ? tab.title : displayAddress(tab));
    const float iconSlot = showIcon ? 22.f : 0.f;
    const std::string label = fitToolbarLabel(renderer, title, available - iconSlot);
    const float labelWidth = renderer.measureTextWidth(label, 13, FontWeight::Regular);
    const float total = showIcon ? (label.empty() ? 16.f : 22.f + labelWidth) : labelWidth;
    const float restingStart = clampf(r.center().x - total / 2, left, std::max(left, right - total));
    if (available < 16 && !editor) return;
    const float p = addressProgress();
    const float iconX = lerpf(restingStart, r.x + (page ? 34.f : 10.5f), p);
    const float titleX = lerpf(restingStart + iconSlot, r.x + (page ? (showIcon ? 52.f : 34.f) : 30.f), p);
    if (showIcon && hintAlpha < 0.995f) {
        const float contentAlpha = 1.f - hintAlpha;
        const Rect icon{iconX, cy - 8, 16, 16};
        if (editor && addressCompletion.iconOverride)
            drawToolbarArtwork(addressContext, out, addressCompletion.iconOverride, icon, contentAlpha, addressContext.darkMode ? 1.f : 0.f);
        else if (editor && !addressCompletion.symbolOverride.empty())
            putTextCmd(addressContext, out, addressCompletion.symbolOverride, icon.center().x, cy - .5f,
                       13.5f, FontWeight::Regular, toolbarInk(addressContext, (privateMode ? .76f : .51f) * contentAlpha), 1);
        else
            putTextCmd(addressContext, out, "sf:magnifyingglass", icon.center().x, cy,
                       13.5f, FontWeight::Regular, toolbarInk(addressContext, (privateMode ? .76f : .51f) * contentAlpha), 1);
    }
    if (editor) {
        const float end = r.right() - (reload ? 38.f : 14.f);
        const float start = titleX + 2.f;
        if (end > start)
            drawAddressEditor(addressContext, out, renderer, {start, r.y, end - start, r.h}, label);
    } else {
        if (hintAlpha < 0.995f) {
            const size_t beforeTxt = out.texts.size();
            if (page && title != label)
                drawAddressLabel(addressContext, out, renderer, title, titleX, cy, left, right);
            else
                drawTabLabel(addressContext, out, label, titleX, cy, left, right, true);
            if (!page) styleAddressPrompt(renderer, out, beforeTxt);
            if (hintAlpha > 0.005f) {
                for (size_t ti = beforeTxt; ti < out.texts.size(); ++ti) out.texts[ti].color.w *= (1.f - hintAlpha);
            }
        }
        if (hintAlpha > 0.005f) {
            const std::string hint = "Reader Available";
            const float hintW = renderer.measureTextWidth(hint, 13, FontWeight::Regular);
            const float hintX = clampf(r.center().x - hintW * 0.5f, left, std::max(left, right - hintW));
            putTextCmd(addressContext, out, hint, hintX, cy - .5f, 13, FontWeight::Regular,
                       toolbarInk(addressContext, (privateMode ? .92f : .84f) * hintAlpha), 0, 1,
                       {left, r.y, std::max(0.f, right - left), r.h});
        }
    }
}

void BrowserToolbar::drawDistractionControls(const ElementContext& c, DrawList& out, Renderer& renderer, Rect pill) const {
    const float y = pill.center().y;
    const auto cancel = distractionButtonRect(pill,false);
    const auto done = distractionButtonRect(pill,true);
    const auto iconInk = c.darkMode ? Vec4::rgba(1,1,1,.84f) : Vec4::rgba(.24f,.24f,.27f,.88f);
    const auto statusInk = c.darkMode ? Vec4::rgba(1,1,1,.58f) : Vec4::rgba(.46f,.46f,.49f,1);
    const auto buttonInk = [&](Part part, bool enabled) {
        const bool hover = enabled && hover_.part == part;
        if (c.darkMode) return Vec4::rgba(1,1,1,enabled ? (hover ? 1.f : .86f) : .28f);
        return hover ? Vec4::rgba(.04f,.04f,.06f,1) : Vec4::rgba(.16f,.16f,.19f,enabled ? .86f : .28f);
    };
    putTextCmd(c,out,"sf:eye.slash.fill",pill.x + 19.5f,y,13.5f,FontWeight::Medium,iconInk,1);
    const std::string status = distractionHiddenSessionCount_ == 0 ? "Click an item to hide" :
        std::to_string(distractionHiddenSessionCount_) + (distractionHiddenSessionCount_ == 1 ? " item hidden" : " items hidden");
    const float x = pill.x + 35.f;
    const float w = std::max(0.f,cancel.x - 8.f - x);
    if (w > 0) putTextCmd(c,out,fitToolbarLabel(renderer,status,w),x,y,13.f,FontWeight::Regular,statusInk,0,1,
                          {x,pill.y,w,pill.h});
    drawButtonPress(c, out, {Part::DistractionCancel, selected}, cancel.center());
    if (distractionHiddenSessionCount_ > 0)
        drawButtonPress(c, out, {Part::DistractionDone, selected}, done.center());
    putTextCmd(c,out,"sf:xmark",cancel.center().x,y,12.f,FontWeight::Regular,buttonInk(Part::DistractionCancel,true),1);
    putTextCmd(c,out,"sf:checkmark",done.center().x,y,12.f,FontWeight::Regular,
               buttonInk(Part::DistractionDone,distractionHiddenSessionCount_ > 0),1);
}

void BrowserToolbar::drawTabs(const ElementContext &c, DrawList &out, Renderer &renderer) {
    const bool darkFrost = c.darkMode && c.frostedToolbar && !c.custom;
    const bool darkWebTab = c.darkMode && !c.custom && !overviewActive &&
                            !tabs[selected].address.empty();
    // On dark pages the compact selection already has a dark glass face.
    // The additional private tint would cover the page reflection.
    const bool privateTint = privateMode && !darkWebTab;
    auto drawTrack = [&](Rect bounds) {
        const auto first = out.glassMain.size();
        const auto firstBackdrop = out.backdropRects.size();
        drawTabTrack(c, out, bounds);
        if (nativeToolbarBackdrop && out.glassMain.size() == first && out.backdropRects.size() > firstBackdrop) {
            // Native macOS toolbar backdrop leaves toolbarReflections empty; keep the
            // recessed track in glassMain so the live punchout never erases it.
            const auto fill = out.backdropRects.back().fillColor;
            out.backdropRects.pop_back();
            auto surface = makeGlassCmd(c, bounds, 18, GlassVariant::Inactive);
            surface.refractionHeight = -1.f;
            surface.refractionAmount = 0.f;
            surface.fillColor = fill;
            if (c.darkMode && c.frostedToolbar) {
                surface.faceWhite = .76f;
                surface.faceBlack = .045f;
                surface.maxLuma = .44f;
                surface.rimHighlightAmount = .12f * c.optRim;
            }
            out.glassMain.push_back(surface);
        }
        if (out.glassMain.size() > first) {
            auto& trackGlass = out.glassMain.back();
            if (nativeToolbarBackdrop && !c.frostedToolbar && !c.custom && out.toolbarReflections.empty()) {
                auto surface = makeGlassCmd(c, bounds, 18, GlassVariant::ControlPill);
                surface.refractionAmount = 16.0f * c.optRefract;
                surface.refractionHeight = 10.0f * c.optBevel;
                surface.blurMix = clampf(0.42f * c.optBlur, 0.f, 1.f);
                surface.dispersion = 0.24f;
                surface.saturation = (c.darkMode ? 1.28f : 1.24f) * c.optSaturation;
                surface.fillColor = c.darkMode
                    ? Vec4::hex(c.blackBackdrop ? 0x1a1a1c : 0x242426, .54f)
                    : Vec4::hex(0xe8e8ec, .62f);
                surface.faceWhite = c.darkMode ? .56f : .96f;
                surface.faceBlack = c.darkMode ? .07f : .04f;
                surface.rimHighlightAmount = (c.darkMode ? .22f : .16f) * c.optRim;
                surface.shadowAlpha = (c.darkMode ? .14f : .025f) * c.optShadow;
                surface.shadowBlur = 4.0f;
                surface.shadowOffsetY = 1.0f;
                surface.hdrRestingSheenOpacity = 0.f;
                surface.hdrRestingExposure = (c.displayHeadroom > 1.02f && !c.darkMode) ? 1.65f : 1.f;
                surface.hdrRestingRimStrength = (c.displayHeadroom > 1.02f && !c.darkMode) ? .90f : 0.f;
                surface.hdrMaxHeadroom = toolbarGlassCeiling(surface, 1.46f);
                surface.transparency = 0.f;
                trackGlass = surface;
            } else if (darkFrost) {
                trackGlass.fillColor = Vec4::hex(0xffffff, .085f);
            } else if (!c.darkMode && c.frostedToolbar && !c.custom) {
                trackGlass.fillColor = toolbarInk(c, .112f);
            } else if (c.darkMode && !c.custom) {
                trackGlass.faceBlack = .07f;
                trackGlass.fillColor = Vec4::hex(c.blackBackdrop ? 0x1a1a1c : 0x242426, .54f);
            }
            if (darkWebTab && !c.frostedToolbar) {
                trackGlass.faceBlack = .012f;
                trackGlass.faceWhite = .72f;
                trackGlass.fillColor.w = .24f;
            }
        }
    };
    GlassStyleOverride selectionStyle = safarium::darkTabSelectionStyle(c);
    if (privateMode && darkWebTab) {
        selectionStyle.hdrRestingExposure = 1.f;
        selectionStyle.hdrMaxHeadroom = 1.f;
    }
    if (darkWebTab && !editing_) {
        // The refractive track is darker. Match the same #363839 face on a
        // #17191a page in both modes while keeping backdrop transmission equal.
        selectionStyle.fillColor = Vec4::hex(c.frostedToolbar ? 0x868686 : 0xd1d1cb, .16f);
        selectionStyle.faceBlack = 0.f;
        selectionStyle.faceWhite = .96f;
        selectionStyle.maxLuma = .36f;
    }
    const float distT = clampf(distractionMorph_.value, 0.f, 1.f);
    auto applySliceAlphaAndClip = [&](size_t rectStart, size_t imgStart, size_t textStart, float alpha, Rect clipBox) {
        const Vec4 clipV{clipBox.x, clipBox.y, std::max(0.f, clipBox.w), std::max(0.f, clipBox.h)};
        auto intersect = [&](Vec4& c) {
            if (clipV.z <= 0.f || clipV.w <= 0.f) return;
            if (c.z <= 0.f || c.w <= 0.f) { c = clipV; return; }
            const float x0 = std::max(c.x, clipV.x), y0 = std::max(c.y, clipV.y);
            const float x1 = std::min(c.x + c.z, clipV.x + clipV.z), y1 = std::min(c.y + c.w, clipV.y + clipV.w);
            c = (x1 > x0 && y1 > y0) ? Vec4{x0, y0, x1 - x0, y1 - y0} : Vec4{-2.f, -2.f, 1.f, 1.f};
        };
        for (size_t j = rectStart; j < out.uiMainRects.size(); ++j) {
            out.uiMainRects[j].fillColor.w *= alpha;
            out.uiMainRects[j].borderColor.w *= alpha;
            out.uiMainRects[j].shadowColor.w *= alpha;
            intersect(out.uiMainRects[j].clipRect);
        }
        for (size_t j = imgStart; j < out.images.size(); ++j) {
            if (out.images[j].style.layer == ImageLayer::Main) {
                out.images[j].style.opacity *= alpha;
                intersect(out.images[j].style.clipRect);
            }
        }
        for (size_t j = textStart; j < out.texts.size(); ++j) {
            if (out.texts[j].tier == 1) {
                out.texts[j].color.w *= alpha;
                intersect(out.texts[j].clipRect);
            }
        }
    };
    if (distT > 0.002f) {
        const bool standalone = standaloneAddress();
        const Rect dTrack = distractionTrack_.w > 1.f ? distractionTrack_ : track_;
        const Rect nTrack = normalTrack_.w > 1.f ? normalTrack_ : track_;
        auto lerpR = [](Rect a, Rect b, float t) -> Rect {
            return {lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.w, b.w, t), lerpf(a.h, b.h, t)};
        };
        const Rect curTrack = lerpR(nTrack, dTrack, distT);
        const Rect nPill = standalone
            ? nTrack
            : ((selected >= normalFirst_ && selected - normalFirst_ < int(normalSlots_.size()))
                   ? normalSlots_[selected - normalFirst_].inset(3.f)
                   : nTrack.inset(3.f));
        const Rect dPill = dTrack.inset(standalone ? 0.f : 3.f);
        const Rect curPill = lerpR(nPill, dPill, distT);

        auto context = selectedAddressContext(c, false);
        if (privateMode) context.darkMode = true;
        if (standalone) {
            const auto fg = out.glassMain.size(), fr = out.uiMainRects.size();
            drawToolbarSurface(context, out, curPill);
            if (privateMode) applyPrivatePillSurface(c, out, fg, fr);
        } else {
            drawTrack(curTrack);
            const float inactiveAlpha = clampf(1.f - distT / 0.45f, 0.f, 1.f);
            if (inactiveAlpha > 0.002f && normalSlots_.size() == size_t(normalVisible_)) {
                const Rect trackClip{curTrack.x + 2.f, curTrack.y, std::max(0.f, curTrack.w - 4.f), curTrack.h};
                const size_t r0 = out.uiMainRects.size(), i0 = out.images.size(), t0 = out.texts.size();
                for (int i = normalFirst_ + 1; i < normalFirst_ + normalVisible_; ++i) {
                    if (i == selected || i - 1 == selected || tabs[i].pinned || tabs[i - 1].pinned) continue;
                    drawTabDivider(c, out, {normalSlots_[i - normalFirst_].x, curTrack.center().y}, .15f);
                }
                for (int i = normalFirst_; i < normalFirst_ + normalVisible_; ++i) {
                    if (i == selected) continue;
                    drawTab(c, out, renderer, i, normalSlots_[i - normalFirst_], false, false);
                }
                applySliceAlphaAndClip(r0, i0, t0, inactiveAlpha, trackClip);
            }
            const auto fg = out.glassMain.size(), fr = out.uiMainRects.size();
            drawTabSurface(context, out, curPill, false, false, false, false, selectionStyle);
            if (privateTint) applyPrivatePillSurface(c, out, fg, fr);
        }
        const float addrAlpha = clampf(1.f - distT / 0.42f, 0.f, 1.f);
        if (addrAlpha > 0.002f) {
            const size_t r0 = out.uiMainRects.size(), i0 = out.images.size(), t0 = out.texts.size();
            const Rect pillSlot = standalone ? curPill : curPill.inset(-3.f);
            drawTab(context, out, renderer, selected, pillSlot, false, true);
            applySliceAlphaAndClip(r0, i0, t0, addrAlpha, curPill);
        }
        const float ctrlAlpha = clampf((distT - 0.36f) / 0.64f, 0.f, 1.f);
        if (ctrlAlpha > 0.002f) {
            const size_t r0 = out.uiMainRects.size(), i0 = out.images.size(), t0 = out.texts.size();
            drawDistractionControls(context, out, renderer, curPill);
            applySliceAlphaAndClip(r0, i0, t0, ctrlAlpha, curPill);
        }
        return;
    }
    if (standaloneAddress()) {
        drawStandaloneAddress(c, out, renderer);
        if (dragging_) drawDrag(c, out, renderer);
        return;
    }
    Rect track = visualTrackRect();
    // Grow the compact track with its tabs instead of flashing the final width.
    if (!dragging_ && !dropFromSlots_.empty() && visible_ > 0 &&
        dropDuration_ != safarium::Metrics::kCrossWindowTabDropDuration) {
        const auto first = visualTabRect(first_);
        const auto last = visualTabRect(first_ + visible_ - 1);
        if (first.w > 0 && last.right() > first.x)
            track = {first.x, track.y, last.right() - first.x, track.h};
    }
    drawTrack(track);
    const bool switching = departing_ >= 0 && previousSlots_.size() == size_t(visible_);
    const int landing = !dragging_ && !dropFromSlots_.empty() ? selected : -1;
    const float swFrac = switching && transition.duration > 0.f ? clampf(switchTime_ / transition.duration, 0.f, 1.f) : 1.f;
    const float swEase = transition.curve ? transition.curve(swFrac) : (swFrac * swFrac * (3.f - 2.f * swFrac));
    for (int i = first_ + 1; i < first_ + visible_; ++i) {
        if (tabs[i].pinned || tabs[i-1].pinned || dragging_) continue;
        const bool nextToSelected = (i == selected || i - 1 == selected);
        const bool nextToDeparting = switching && (i == departing_ || i - 1 == departing_);
        float divOpacity = 1.f;
        if (nextToSelected && !switching) continue;
        if (nextToSelected) divOpacity = 1.f - swEase;
        else if (nextToDeparting) divOpacity = swEase;
        if (hoveredTab_ == i || hoveredTab_ == i - 1) divOpacity = 0.f;
        if (divOpacity <= 0.004f) continue;
        const float divX = visualTabRect(i).x;
        if (reorderLift_.landingWhere([&](int index) {
            const auto cover = visualTabRect(index);
            return divX > cover.x && divX < cover.right();
        }, landing) >= 0) continue;
        drawTabDivider(c, out, {divX, track_.center().y}, .15f * divOpacity);
    }
    if (!dragging_ || down_.i != selected) {
        Rect pill = dragging_ ? dragSlots_[selected - first_].inset(3, 3) : selectionRect();
        const float scale = reorderLift_.landingScale(selected);
        const ScopedPopoverTransform settle(out, {pill.center(), scale, 1.f});
        pill = tabLiftBounds(pill, scale);
        const bool compactHover = actionsVisible_ && !editing_ && pill.w < 170;
        auto addressContext = selectedAddressContext(c, editing_);
        if (privateMode) addressContext.darkMode = true;
        const auto firstGlass = out.glassMain.size();
        const auto firstRect = out.uiMainRects.size();
        drawTabSurface(addressContext, out, pill, !dragging_ && departing_ < 0 && actionsVisible_, editing_, compactHover,
                       (overviewActive || tabs[selected].address.empty()), selectionStyle);
        if (!privateTint && !addressContext.windowActive && !c.custom && out.uiMainRects.size() > firstRect) {
            out.uiMainRects[firstRect].fillColor = addressContext.darkMode
                ? Vec4::rgba(1.f, 1.f, 1.f, .10f)
                : Vec4::rgba(1.f, 1.f, 1.f, .24f);
            out.uiMainRects[firstRect].borderColor = addressContext.darkMode
                ? Vec4::rgba(1.f, 1.f, 1.f, .16f)
                : Vec4::rgba(0.f, 0.f, 0.f, .16f);
        }
        if (!privateMode && c.windowActive && out.glassMain.size() > firstGlass) {
            auto& g = out.glassMain.back();
            const bool isStartPage = !overviewActive && tabs[selected].address.empty();
            if (isStartPage && !c.darkMode) {
                if (!c.custom) {
                    // Match macOS 27 Safari Start Page active tab PQ profile over
                    // behind-window vibrancy (~155 nits): ~193 nits (0.95x) center
                    // face, ~238 nits 2nd-px shoulder, and ~276 nits (1.36x) lips.
                    g.blurMix = std::min(g.blurMix, .45f);
                    g.rimHighlightAmount = .26f * c.optRim;
                    g.fillColor = Vec4::hex(0xffffff, .44f);
                    g.faceBlack = .08f;
                    g.faceWhite = 1.12f;
                    g.maxLuma = 1.f;
                    if (g.hdrDisplayHeadroom > 1.02f && g.hdrMaxHeadroom > 1.f) {
                        g.hdrRestingExposure = std::min(g.hdrDisplayHeadroom, 276.4f / 203.f);
                        g.hdrRestingSheenOpacity = .10f;
                        g.hdrRestingRimStrength = 1.f;
                    } else {
                        g.hdrRestingSheenOpacity = 0.f;
                    }
                }
            } else if (!c.darkMode) {
                if (!c.custom) {
                    // Keep the reflection on the horizontal lips of the control pill.
                    g.blurMix = std::min(g.blurMix, .45f);
                    g.rimHighlightAmount = .26f * c.optRim;
                    if (nativeToolbarBackdrop && !editing_) {
                        // The native layer already supplies the frost. Transmit
                        // the live page through the address field while lifting
                        // the HDR white face (~217 nits) and both horizontal
                        // specular lips (~260 nits) to match the PQ reference.
                        g.fillColor = Vec4::hex(0xffffff, .27f);
                        // Compensate for the recessed track without changing
                        // contrast between the colors passing beneath it.
                        g.faceBlack = .13f;
                        g.faceWhite = 1.10f;
                        g.maxLuma = 1.f;
                        if (g.hdrDisplayHeadroom > 1.02f && g.hdrMaxHeadroom > 1.f) {
                            // Account for translucent compositing over the native
                            // backdrop so the center face sits near 217 nits (1.070x)
                            // and both specular lips peak near 260 nits (1.282x).
                            g.hdrRestingExposure = std::min(g.hdrDisplayHeadroom, 1.11f);
                            g.hdrRestingSheenOpacity = .27f;
                            g.hdrRestingRimStrength = .68f;
                        } else {
                            g.hdrRestingSheenOpacity = 0.f;
                        }
                    } else if (g.hdrDisplayHeadroom > 1.02f && g.hdrMaxHeadroom > 1.f) {
                        // PQ HDR reference on white page: 217.3 nits (1.070x) across
                        // the center face and 260.3 nits (1.282x) on both horizontal lips
                        // relative to 203-nit SDR white.
                        if (nativeToolbarBackdrop && editing_) {
                            g.fillColor = Vec4::hex(0xffffff, .92f);
                            g.faceBlack = .08f;
                        }
                        g.faceWhite = 1.16f;
                        g.maxLuma = 1.f;
                        g.hdrRestingExposure = std::min(g.hdrDisplayHeadroom, 260.3f / 203.f);
                        g.hdrRestingSheenOpacity = .26f;
                        g.hdrRestingRimStrength = .96f;
                    }
                }
            } else if (c.displayHeadroom > 1.02f && g.hdrMaxHeadroom > 1.f) {
                g.hdrRestingExposure = std::min(c.displayHeadroom, 1.08f);
                g.hdrMaxHeadroom = std::min({c.displayHeadroom, g.hdrMaxHeadroom, 1.05f});
                g.hdrRestingSheenOpacity = 0.f;
                g.hdrRestingRimStrength = .20f;
            }
        }
        if (privateTint) applyPrivatePillSurface(c, out, firstGlass, firstRect);
        if (out.glassMain.size() > firstGlass) {
            auto& tab = out.glassMain.back();
            const float landing = reorderLift_.landingProgress(selected);
            if (!dragging_ && landing == 0.f) rememberTabColor(tab);
            if (landing > 0.f) {
                const auto restColor = tab.tintColor.w > 0.f ? tab.tintColor : tab.fillColor;
                tintDraggedTab(addressContext, tab, landing, restColor);
                tab.fillColor.w *= 1.f - landing;
            }
        }
        if (selection_.contains(selected))
            out.uiMainRects.push_back(makeRectCmd(c, pill, 15, {}, toolbarInk(c, c.darkMode ? .36f : .26f), 1.5f));
        safarium::drawSafariAddressFocusRing(c, out, pill, addressProgress());
        drawLoadingProgress(addressContext, out, pill);
    } else if (!drag_.outside && dragDepartingTab_ >= first_ && dragDepartingTab_ < first_ + visible_ &&
               dragDepartingTab_ != down_.i && dragMorphElapsed_ < .15f) {
        const float fade = 1.f - clampf(dragMorphElapsed_ / .15f, 0.f, 1.f);
        const Rect oldPill = dragSlots_[dragDepartingTab_ - first_].inset(3, 3);
        const Vec4 ghostFill = privateTint
            ? Vec4::rgba(.34f, .34f, .36f, .42f * fade * fade)
            : (c.darkMode ? Vec4::hex(0xffffff, .16f * fade * fade)
                          : Vec4::hex(0xffffff, .44f * fade * fade));
        out.uiMainRects.push_back(makeRectCmd(c, oldPill, 15, ghostFill));
    }
    for (int i = first_; i < first_ + visible_; ++i) {
        if (dragging_ && down_.i == i) continue;
        Rect r = dragging_ ? dragSlots_[i - first_] : visualTabRect(i);
        // Glide every slot continuously while crossfading active/inactive typography
        // cleanly without freezing or blinking out mid-transition.
        bool current = i == selected;
        float opacity = 1.f;
        if (switching) {
            if (i == departing_ || current) {
                const float split = 0.36f;
                if (swFrac < split) {
                    current = (i == departing_);
                    const float u = clampf(swFrac / split, 0.f, 1.f);
                    opacity = (1.f - u) * (1.f - u);
                } else {
                    const float u = clampf((swFrac - split) / (1.f - split), 0.f, 1.f);
                    opacity = 1.f - (1.f - u) * (1.f - u);
                }
            }
        }
        const auto rectStart = out.uiMainRects.size(), textStart = out.texts.size(), imageStart = out.images.size();
        ElementContext tabCtx = c;
        if (current && privateMode) tabCtx.darkMode = true;
        const auto clip = reorderLift_.landingClip(i, r, [this](int n) { return visualTabRect(n); }, landing);
        const float scale = reorderLift_.landingScale(i);
        const ScopedPopoverTransform settle(out, {r.center(), scale, 1.f}, clip);
        drawTab(tabCtx, out, renderer, i, tabLiftBounds(r, scale), false, current);
        if (opacity < 1) {
            for (auto j = rectStart; j < out.uiMainRects.size(); ++j) {
                out.uiMainRects[j].fillColor.w *= opacity;
                out.uiMainRects[j].borderColor.w *= opacity;
            }
            for (auto j = imageStart; j < out.images.size(); ++j)
                out.images[j].style.opacity *= opacity;
            for (auto j = textStart; j < out.texts.size(); ++j)
                out.texts[j].color.w *= opacity;
        }
    }
    if (dragging_) drawDrag(c, out, renderer);
    drawExternalTab(c, out, renderer, track_, externalDropSlotRect());
}

void BrowserToolbar::drawExternalTab(const ElementContext& c, DrawList& out, Renderer& renderer,
                                     Rect track, Rect slot) {
    if (externalDropGhostActive_ && externalDropGhostMorph_ > 0.01f &&
        slot.w > 10.f && slot.h > 10.f) {
        const float pm = externalDropGhostMorph_ * externalDropGhostMorph_ * (3.f - 2.f * externalDropGhostMorph_);
        const float pillW = std::max(28.f, slot.w - 5.f);
        const float pillH = std::max(24.f, slot.h - 6.f);
        const float cx = clampf(externalDropPointer_.x, track.x + pillW * 0.5f,
                                std::max(track.x + pillW * 0.5f, track.right() - pillW * 0.5f));
        const float cy = track.center().y;
        Rect card{cx - pillW * 0.5f, cy - pillH * 0.5f, pillW, pillH};
        const float liftScale = lerpf(0.92f, 1.035f, pm);
        const ScopedPopoverTransform lift(out, {card.center(), liftScale, 1.f});
        card = tabLiftBounds(card, liftScale);
        auto face = c;
        if (privateMode) face.darkMode = true;
        drawReorderingTabGlass(face, out, card, pm, restingTabColor_);
        if (!out.glassOverlay.empty()) {
            auto& g = out.glassOverlay.back();
            g.transparency = 1.f - (1.f - g.transparency) * pm;
        }
        const float iconSz = 16.f;
        const bool hasIcon = bool(externalDropGhostTab_.favicon);
        const bool pinnedOnly = externalDropPinned_ || card.w < 56.f;
        const Vec4 ink = toolbarInk(face, .90f * pm);
        auto drawGhostIcon = [&](Rect iconRect) {
            const size_t img0 = out.images.size();
            const size_t rect0 = out.uiMainRects.size();
            externalDropGhostTab_.favicon(face, out, iconRect, pm);
            for (size_t j = img0; j < out.images.size(); ++j) {
                out.images[j].style.layer = ImageLayer::Overlay;
                out.images[j].style.opacity *= pm;
            }
            for (size_t j = rect0; j < out.uiMainRects.size(); ++j) {
                auto r = out.uiMainRects[j];
                r.fillColor.w *= pm;
                r.borderColor.w *= pm;
                out.uiOverlayRects.push_back(r);
            }
            if (out.uiMainRects.size() > rect0) out.uiMainRects.resize(rect0);
        };
        if (pinnedOnly) {
            if (hasIcon) {
                drawGhostIcon({card.center().x - iconSz * 0.5f, card.center().y - iconSz * 0.5f, iconSz, iconSz});
            } else {
                const std::string lbl = fitToolbarLabel(renderer, externalDropGhostTab_.title, card.w - 10.f);
                putTextCmd(face, out, lbl, card.center().x, card.center().y, 12.f, FontWeight::Medium, ink, 1, 2,
                           {card.x, card.y, card.w, card.h});
            }
        } else {
            const float pad = 12.f;
            float textLeft = card.x + pad;
            if (hasIcon) {
                drawGhostIcon({textLeft, card.center().y - iconSz * 0.5f, iconSz, iconSz});
                textLeft += iconSz + 6.f;
            }
            const float availW = std::max(8.f, card.right() - pad - textLeft);
            const std::string lbl = fitToolbarLabel(renderer, externalDropGhostTab_.title, availW);
            putTextCmd(face, out, lbl, textLeft, card.center().y, 12.f, FontWeight::Medium, ink, 0, 2,
                       {textLeft, card.y, availW, card.h});
        }
    }
}

void BrowserToolbar::drawDrag(const ElementContext &c, DrawList &out, Renderer &renderer) {
    Rect card = drag_.frame(dragHomeRect_, track_, origin_, mouse_);
    const float morph = drag_.progress();
    if (drag_.outside || morph > 0.f)
        drawDetachedTab(c, out, renderer, down_.i, mouse_, card, morph, reorderLift_.scale());
    else
        drawDragCard(c, out, renderer, down_.i, card, 0.f, reorderLift_.scale(), false);
}

void BrowserToolbar::drawDetachedTab(const ElementContext& c, DrawList& out, Renderer& renderer, int index,
                                     Vec2 pointer, Rect card, float morph, float lift, const DragFace& drawFace) {
    detachedPreviewRelative_ = {card.x - pointer.x, card.y - pointer.y, card.w, card.h};
    if (externalDropHideMorph_ >= .99f) return;
    const float pm = externalDropHideMorph_ * externalDropHideMorph_ * (3.f - 2.f * externalDropHideMorph_);
    DrawList& layer = out.popupTarget ? *out.popupTarget : out;
    const ScopedPopoverTransform fade(layer, {card.center(), 1.f, 1.f - pm});
    if (pm > 0.f) {
        const auto home = drawFace && separateTabRect ? separateTabRect(index) : dragHomeRect_;
        const float w = lerpf(card.w, std::max(28.f, home.w - 5.f), pm);
        const float h = lerpf(card.h, std::max(24.f, home.h - 6.f), pm);
        const Vec2 center = card.center();
        card = {center.x - w * 0.5f, center.y - h * 0.5f, w, h};
    }
    drawDragCard(c, out, renderer, index, card, morph, lift, true, drawFace);
}

void BrowserToolbar::drawSingleTabDragPreview(const ElementContext& c, DrawList& out, Renderer& renderer,
                                               int index, Vec2 pointer) {
    if (index < 0 || index >= int(tabs.size())) return;
    const float w = drag_.previewWidth, h = drag_.previewHeight;
    detachedPreviewRelative_ = {-w * .5f, -h * .5f, w, h};
    drawDragCard(c, out, renderer, index, detachedPreviewAt(pointer), 1.f, 1.f, true);
}

void BrowserToolbar::drawDragCard(const ElementContext& c, DrawList& out, Renderer& renderer,
                                 int index, Rect card, float t, float liftScale, bool detached, const DragFace& drawFace) {
    const bool overflow =
        out.popupTarget && (detached ||
                            card.y < 0 || card.bottom() > height_ || card.x < 0 || card.right() > width_);
    DrawList &layer = overflow ? *out.popupTarget : out;
    if (overflow) {
        layer.popupFrame = card.inset(-12);
        layer.popupIgnoresMouse = true;
    }
    const float scale = lerpf(liftScale, 1.f, t);
    const ScopedPopoverTransform lift(layer, {card.center(), scale, 1.f});
    card = tabLiftBounds(card, scale);
    const float width = card.w, height = card.h;
    if (!detached) {
        auto face = c;
        if (privateMode && index == selected) face.darkMode = true;
        drawReorderingTabGlass(face, layer, card, reducedMotion_ ? 1.f : reorderLift_.progress(), restingTabColor_);
    } else {
        // The framework selects glass at exactly zero. The first detached
        // frame can be drawn before tick has advanced the card transition.
        drawLiftedTab(c, layer, card, std::max(.001f, t));
        if (!layer.uiOverlayRects.empty())
            layer.uiOverlayRects.back().radius = lerpf(15.f, 0.f, t);
    }
    const float imageAlpha = clampf((t - .25f) * 2, 0, 1);
    // Retire the address/title before the thumbnail (or its fallback title)
    // appears at the same center point.
    const float faceAlpha = 1.f - clampf((t - .05f) / .25f, 0.f, 1.f);
    if (imageAlpha > 0) {
        const auto first = layer.uiOverlayRects.size(), label = layer.texts.size(), image = layer.images.size();
        if (drawDragPreview)
            drawDragPreview(c, layer, index, card);
        else
            putTextCmd(c, layer, fitToolbarLabel(renderer, tabs[index].title, width - 12), card.center().x,
                       card.center().y, 13, regular, toolbarInk(c, .86f), 1, 2, {card.x, card.y, width, height});
        for (auto j = first; j < layer.uiOverlayRects.size(); ++j) {
            auto &rect = layer.uiOverlayRects[j];
            rect.fillColor.w *= imageAlpha;
            rect.borderColor.w *= imageAlpha;
            rect.shadowColor.w *= imageAlpha;
        }
        for (auto j = image; j < layer.images.size(); ++j)
            layer.images[j].style.opacity *= imageAlpha;
        for (auto j = label; j < layer.texts.size(); ++j)
            layer.texts[j].color.w *= imageAlpha;
    }
    if (faceAlpha <= 0.f) return;
    static thread_local DrawList lifted;
    lifted.clear();
    ElementContext tabCtx = c;
    if (index == selected && privateMode) tabCtx.darkMode = true;
    if (drawFace) drawFace(lifted, card);
    else drawTab(tabCtx, lifted, renderer, index, {card.x - 2.5f, card.center().y - 18, width + 5, 36}, true, index == selected);
    const size_t baseOverlayRects = layer.uiOverlayRects.size();
    for (auto &rect : lifted.uiMainRects) {
        rect.fillColor.w *= faceAlpha;
        rect.borderColor.w *= faceAlpha;
        layer.uiOverlayRects.push_back(rect);
    }
    for (auto &rect : lifted.uiOverlayRects) {
        rect.fillColor.w *= faceAlpha;
        rect.borderColor.w *= faceAlpha;
        layer.uiOverlayRects.push_back(rect);
    }
    for (auto &image : lifted.images) {
        image.style.layer = ImageLayer::Overlay;
        image.style.opacity *= faceAlpha;
        image.afterRects = baseOverlayRects + std::min(image.afterRects, lifted.uiMainRects.size());
        layer.images.push_back(std::move(image));
    }
    for (auto &text : lifted.texts) {
        text.tier = 2;
        text.color.w *= faceAlpha;
        layer.texts.push_back(std::move(text));
    }
}

void BrowserToolbar::resetAddressScroll() {
    addressScroll_ = {};
    scrollInAddressPanel_.reset();
    wheelReleaseTime_ = 0;
}

void BrowserToolbar::resetAddressPanelScroll(float scrollY) {
    resetAddressScroll();
    if (scrollY > 0.f) {
        addressScroll_.updateMetrics({.scrollY = scrollY, .contentHeight = addressPanelHeight,
                                      .viewportHeight = addressPanel().h, .synchronousPosition = true}, true, time_);
    }
}

void BrowserToolbar::syncAddressScroll(Rect panel) {
    addressScroll_.reducedMotion = reducedMotion_;
    addressScroll_.updateMetrics({.scrollY = addressScroll_.estimatedScrollY(),
                                  .contentHeight = addressPanelHeight,
                                  .viewportHeight = panel.h,
                                  .synchronousPosition = true}, true, time_);
}

float BrowserToolbar::addressPanelScrollY() const {
    return addressScroll_.estimatedScrollY() - addressScroll_.overscrollY();
}

bool BrowserToolbar::scrollAddressPanel(const InputEvent &event) {
    using P = ScrollPhase;
    const Rect panel = addressPanel();
    const bool visible = editing_ && active_ && drawAddressContent && panel.w > 0 && panel.h > 0;
    const bool inside = visible && panel.contains({event.x, event.y});
    const bool wheel = event.phase == P::Unspecified;
    // Route a whole trackpad gesture, including its zero-delta release and
    // momentum, to the view where it started even if the pointer moves.
    if (wheel || event.phase == P::MayBegin || event.phase == P::Began)
        scrollInAddressPanel_ = inside;
    const bool captured = scrollInAddressPanel_.value_or(inside);
    if (wheel || event.phase == P::Cancelled || event.phase == P::MomentumEnded)
        scrollInAddressPanel_.reset();
    if (!captured) return false;
    if (!visible) return true;

    syncAddressScroll(panel);
    auto input = event;
    // Platform wheel deltas are already in points. A phase-less wheel
    // needs a short idle deadline in place of a finger-up event.
    if (wheel) {
        input.phase = wheelReleaseTime_ > 0 ? P::Changed : P::Began;
        wheelReleaseTime_ = time_ + .08f;
    } else {
        wheelReleaseTime_ = 0;
    }
    addressScroll_.handle(input, time_);
    if (addressInput) addressInput(event, panel);
    return true;
}

Rect BrowserToolbar::addressPanel() const {
    // Exact AddressBarPopoverView.swift: 576pt Compact, 652pt Separate/Vertical, 12pt margin, 5/8pt gap.
    const bool standalone = standaloneAddress();
    const float targetW = goldenGateSuggestions ? 438.f : standalone ? 652.f : 576.f;
    const float minX = contentLeft_ + 12.f;
    const float maxW = std::max(0.f, width_ - minX - 12.f);
    const float w = std::min(targetW, maxW);
    const float x = clampf(std::round(tabRect(selected).center().x - w * .5f), minX, std::max(minX, width_ - w - 12.f));
    const float y = standalone ? 52.f : 49.f;
    const float maxH = std::min(standalone ? 626.f : 560.f, std::max(0.f, height_ - y - 12.f));
    return {x, y, w, std::max(0.f, std::min(addressPanelHeight, maxH))};
}
void BrowserToolbar::drawToolTip(const ElementContext &c, DrawList &out, Renderer &renderer) const {
    if (editing_ || addressSlide_.elapsed > .005f || !active_ || dwell_ < toolTipDelay ||
        toolTipDelay < 0 || down_.part != Part::Empty || menu_.isOpen() || downloads.isOpen())
        return;
    if (hover_.part == Part::Tab || previewTab_ >= 0) return;
    std::string label;
    switch (hover_.part) {
    case Part::Side:
        label = sidebarHeader_ ? (hover_.i ? "Hide sidebar" : "New Tab") : (hover_.i ? "Show tab groups" : "Show sidebar");
        break;
    case Part::Nav:
        label = hover_.i ? "Go forward" : "Go back";
        break;
    case Part::Extension:
        if (hover_.i < int(extensions.buttons.size())) label = extensions.buttons[hover_.i].toolTip;
        break;
    case Part::Profile:
        label = profileBadge.name.empty() ? "Profiles" : ("Profile: " + profileBadge.name);
        break;
    case Part::LeftTools:
    case Part::Tools:
    case Part::Privacy: {
        const auto* group = actionGroupFor(hover_.part);
        if (group && hover_.i >= 0 && hover_.i < int(group->buttons.size()))
            label = group->buttons[hover_.i].toolTip;
        if (label.empty() && hover_.part == Part::Privacy) label = "Privacy Report";
        break;
    }
    case Part::Page:
        label = "Page Menu";
        break;
    case Part::Translate:
        label = translateActive_ ? "Translation Options" : "Translate";
        break;
    case Part::DistractionBadge:
        label = std::to_string(hiddenDistractingItemsCount_) + (hiddenDistractingItemsCount_ == 1 ? " Hidden Distracting Item" : " Hidden Distracting Items");
        break;
    case Part::DistractionCancel:
        label = "Cancel";
        break;
    case Part::DistractionDone:
        label = "Done";
        break;
    case Part::Close:
        label = "Close tab";
        break;
    case Part::Reload:
        label = pageLoading ? "Stop Loading" : "Reload this page";
        break;
    default:
        return;
    }
    if (label.empty()) return;
    float w = std::min(width_, renderer.measureTextWidth(label, 11, regular) + 12);
    Rect box{clampf(mouse_.x, 0, width_ - w), mouse_.y + (editing_ ? 18 : 25), w, 21};
    drawToolTipLabel(c, out, box, label);
}

std::string BrowserToolbar::previewHost(const BrowserTab& tab) const {
    const bool start = tab.address.empty() || tab.address == "safarium://start";
    std::string host = displayAddress(tab);
    if (start) host = "Favorites & Recently Viewed";
    else {
        // Domain in the preview is independent of the full-address preference.
        auto scheme = tab.address.find("://");
        if (scheme != std::string::npos) {
            auto authority = tab.address.substr(scheme + 3);
            authority = authority.substr(0, authority.find_first_of("/?#"));
            if (auto user = authority.rfind('@'); user != std::string::npos) authority.erase(0, user + 1);
            if (authority.starts_with("www.")) authority.erase(0, 4);
            if (!authority.empty()) host = authority;
        }
    }
    return host;
}

static Vec4 previewTitleInk(const ElementContext& c) {
    return c.darkMode ? Vec4::rgba(1, 1, 1, .95f) : Vec4::rgba(.10f, .10f, .10f, 1.f);
}

static Vec4 previewHostInk(const ElementContext& c, Vec4 light) {
    return c.darkMode ? Vec4::rgba(1, 1, 1, .78f) : light;
}

void BrowserToolbar::drawPreviewGlass(const ElementContext& c, DrawList& out, Rect box) const {
    out.beginOverlayGroup(DrawList::OverlayLayer::Panel);
    const Rect page = out.underlayPunchoutRect;
    // A thumbnail can overlap the toolbar by a few points. Only its exposed
    // caption needs the native page beneath it.
    if (showPreviewGlass && page.x <= box.x && page.y <= std::max(box.y, box.bottom() - 60.f) && page.right() >= box.right() &&
        page.bottom() >= box.bottom() && showPreviewGlass(box, c.darkMode)) return;

    // Composited pages and the Start Page are already in the renderer's backdrop.
    auto style = panelStyle;
    style.cornerRadius = 18.f;
    auto glass = addressPopoverGlass(c, box, style, 1.f);
    glass.shadowBlur = 18.f;
    glass.shadowOffsetY = 6.f;
    out.glassOverlay.push_back(glass);
}

void BrowserToolbar::drawTabPreview(const ElementContext &c, DrawList &out, Renderer &renderer) const {
    if (!showTabPreviews || !active_ || editing_ || menu_.isOpen() || downloads.isOpen()) return;
    if (previewTab_ >= 0 && previewTab_ < int(tabs.size()) && previewFrame_.h >= 60) {
        drawPreviewCard(c, out, renderer, previewTab_, previewFrame_);
        return;
    }
    if (!addressPreviewVisible() || selected >= int(tabs.size())) return;
    const Rect anchor = tabRect(selected);
    const float width = std::min(280.f, width_ - 20.f);
    if (anchor.w <= 0 || width < 60) return;
    const auto& tab = tabs[selected];
    const std::string host = previewHost(tab);
    std::string remaining = tab.title.empty() ? host : tab.title;
    for (auto& ch : remaining) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    constexpr float size = 13.5f;
    const float textWidth = width - 24.f;
    std::vector<std::string> lines;
    while (!remaining.empty() && lines.size() < 3) {
        auto line = renderer.fitText(remaining, textWidth, size, regular);
        if (line == remaining || lines.size() == 2) {
            lines.push_back(line);
            break;
        }
        // Use the renderer's UTF-8-safe prefix for unbroken titles. Only the
        // final line needs an ellipsis, so prefer a whole word when wrapping.
        if (line.ends_with("…")) line.resize(line.size() - std::string_view("…").size());
        if (line.empty()) break;
        auto split = remaining.rfind(' ', line.size());
        if (!split || split == std::string::npos) split = line.size();
        lines.push_back(remaining.substr(0, split));
        remaining.erase(0, remaining.find_first_not_of(' ', split));
    }
    const Rect box{clampf(std::round(anchor.center().x - width * .5f), 10.f, width_ - width - 10.f),
                   std::max(anchor.bottom() + 6.f, out.underlayPunchoutRect.y),
                   width, 40.f + 16.f * lines.size()};
    if (box.bottom() > height_) return;
    drawPreviewGlass(c, out, box);
    const Vec4 clip{box.x + 12.f, box.y, textWidth, box.h};
    float y = box.y + 20.f;
    for (const auto& line : lines) {
        putTextCmd(c, out, line, clip.x, y, size, regular, previewTitleInk(c), 0, 2, clip);
        y += 16.f;
    }
    putTextCmd(c, out, renderer.fitText(host, textWidth, 12.f, regular), clip.x, y + 1.f, 12.f,
               regular, previewHostInk(c, Vec4::rgba(0,0,0,.52f)), 0, 2, clip);
}

void BrowserToolbar::drawPreviewCard(const ElementContext& c, DrawList& out, Renderer& renderer,
                                     int index, Rect box, bool reserveCloseButton) const {
    const auto& tab = tabs[index];
    ElementContext preview = c;
    preview.blackBackdrop = false;
    drawPreviewGlass(preview, out, box);
    if (drawHoverPreview) drawHoverPreview(preview, out, index, box);
    else if (drawDragPreview) drawDragPreview(preview, out, index, {box.x, box.y, box.w, box.h - 60});
    const Rect footer{box.x, box.bottom() - 60, box.w, 60};
    out.uiOverlayRects.push_back(makeRectCmd(preview, {footer.x, footer.y, footer.w, .5f}, 0, toolbarInk(preview, .08f)));
    out.uiOverlayRects.push_back(makeRectCmd(preview, box, 18, {}, toolbarInk(preview, .15f), .5f));
    const Vec4 clip{box.x + 15, footer.y, box.w - (reserveCloseButton ? 59.f : 30.f), footer.h};
    const bool start = tab.address.empty() || tab.address == "safarium://start";
    const auto host = previewHost(tab);
    std::string title = start ? "Start Page" : tab.title.empty() ? host : tab.title;
    const Vec4 titleInk = previewTitleInk(preview);
    const Vec4 domainInk = previewHostInk(preview, Vec4::rgba(.25f, .25f, .27f, 1.f));
    putTextCmd(preview, out, renderer.fitText(title, clip.z, 13.5f, FontWeight::Medium), clip.x, footer.y + 20, 13.5f,
               FontWeight::Medium, titleInk, 0, 2, clip);
    putTextCmd(preview, out, renderer.fitText(host, clip.z, 12.f, regular), clip.x, footer.y + 39, 12,
               regular, domainInk, 0, 2, clip);
}
void BrowserToolbar::drawWindowLights(const ElementContext& c, DrawList& out) const {
    // AppKit handles clicks even when we paint the background window's discs.
    if (!lights.visible) return;
    const int pressed = down_.part == Part::Light && down_ == hover_ ? down_.i : -1;
    auto draw = [&](bool glyphs, float opacity) {
        const auto first = out.uiMainRects.size();
        drawTrafficLights(c, out, lights.offsetX, lights.offsetY, glyphs, &lights, active_, lights.drawLight ? pressed : -1, false);
        if (lights.drawLight) return;
        // Use the same extended-sRGB ceiling as pressed toolbar glass.
        // Keep the lower half saturated and the glyph in the disc shader.
        if (pressed >= 0 && c.windowActive) {
            GlassCmdGPU limits{};
            limits.hdrDisplayHeadroom = c.displayHeadroom;
            limits.hdrMaxHeadroom = c.hdrMaxHeadroom;
            const float peak = toolbarGlassCeiling(limits, GlassShine::pressedExposure);
            for (auto j = first; j < out.uiMainRects.size(); ++j) {
                auto& disc = out.uiMainRects[j];
                if (std::abs(disc.x - (lights.offsetX + pressed * lights.spacing)) > .5f) continue;
                const auto base = disc.fillColor;
                const float gain = peak / std::max({base.x, base.y, base.z, .01f});
                disc.fillColor = lerp4(Vec4::rgba(base.x*gain, base.y*gain, base.z*gain, base.w),
                                       Vec4::rgba(peak, peak, peak, base.w), .29f);
                disc.borderWidth = .5f;
            }
        }
        // Keep the control diameter stable when the group's glyphs fade in.
        for (auto j = first; j < out.uiMainRects.size(); ++j)
            out.uiMainRects[j].fillColor.w *= opacity;
    };
    if (lights.drawLight) return draw(lightGlyphs_ > 0, 1);
    if (lightGlyphs_ < 1) draw(false, 1);
    if (lightGlyphs_ > 0) draw(true, lightGlyphs_);
}

void BrowserToolbar::draw(ElementContext c, DrawList &out, Renderer &renderer, const ElementContext* sidebarContext,
                          std::optional<bool> darkWindow) {
    lastRenderer_ = &renderer;
    nativeCaret_.visible = false;
    updateButtonTracking(0);
    const auto firstText = out.texts.size();
    if (editing_ && active_ && (hover_.part == Part::Editor || down_.part == Part::Editor)) out.textCursor = true;
    c.mouse = mouse_;
    // The browser passes its main-window appearance separately from keyboard focus.
    if (!sidebarContext) c.windowActive = active_;
    c.pointerDown = down_.part != Part::Empty;
    c.time = time_;
    drawWindowLights(c, out);
    ElementContext sideContext = c;
    if (sidebarHeader_ && sidebarContext) {
        const Vec4 sbBg = sidebarContext->darkMode
            ? makeThemeColors(true).sidebarBg
            : Vec4::hex(0xEDECEB, 1.f);
        sideContext.adaptToBackdrop(sbBg);
    }
    drawExtensionClusters(c, sideContext, out);
    leftTools_.draw(c, out, wiggleTime(.22f));
    privacy_.draw(c, out);
    // CustomizeSheet supplies a per-frame handoff, even if layout did not run.
    for (auto* group : {&side_, &nav_, &leftTools_, &tools_, &privacy_, &extensions})
        for (auto& button : group->buttons) button.landingOpacity = 1;
    if (addressVisible()) {
        const ScopedPopoverTransform fade(out, {{}, 1.f, draggedItem == CustomToolbarItem::addressBar ? .25f : 1.f});
        drawTabs(c, out, renderer);
    }
    for (auto i = firstText; i < out.texts.size(); ++i)
        out.texts[i].toolbarCoverage = c.windowActive || out.texts[i].color.w < .999f;
    // A dark toolbar needs dark popovers even in a light window. Keep the
    // dark window appearance when a bright page lightens the toolbar.
    auto overlay = c;
    overlay.darkMode = c.darkMode || darkWindow.value_or(false);
    overlay.blackBackdrop = false;
    if (addressVisible() && addressProgress() > .001f && drawAddressContent && !menu_.isOpen() && !downloads.isOpen()) {
        Rect box = addressPanel();
        if (box.w > 0 && box.h > 0) {
            const float ease = addressProgress();
            box.y -= (1.f - ease) * 6.f;
            const DrawList::ScopedOverlayGroup popover(out, DrawList::OverlayLayer::Popover);
            out.glassOverlay.push_back(addressPopoverGlass(overlay, box, panelStyle, ease));
            // Clip only the contents so the elevation can extend past the panel.
            const PopoverTransform xf{{box.center().x, box.y}, 1.f, ease};
            const ScopedPopoverTransform panelFade(out, xf, box);
            drawAddressContent(overlay, out, box);
        }
    }
    const auto overlayTextStart = out.texts.size();
    drawDownloadsProgressRing(c, out);
    downloads.draw(overlay, out, renderer);
    popupRoom_ = out.popupTarget ? std::max(0.f, out.popupRoom) : 0;
    auto menuContext = overlay;
    const auto savedGlass = menu_.glassStyle;
    if (menu_.anchored() || menu_.isAnimatingClose()) {
        menuContext.materialStyle = MaterialStyle::Vibrant;
        safarium::applyToolbarMenuStyle(menuContext, menu_.glassStyle, safarium::OverlayMaterial::Menu);
    } else if (menu_.isOpen()) {
        menuContext = safarium::contextMenuAppearance(c.darkMode ? c : overlay);
        menuContext.materialStyle = MaterialStyle::Vibrant;
        safarium::applyToolbarMenuStyle(menuContext, menu_.glassStyle, safarium::OverlayMaterial::Menu);
    }
    if (recentMenu_ && menu_.isOpen() && out.popupTarget && menu_.bounds().right() > width_ - 1) {
        DrawList &popup = *out.popupTarget;
        popup.popupFrame = menu_.bounds().inset(-52);
        menu_.draw(menuContext, popup, &renderer);
        for (auto &t : popup.texts)
            t.toolbarCoverage = true;
    } else {
        const auto first = out.glassOverlay.size();
        menu_.draw(menuContext, out, &renderer);
        if (menu_.anchored() || menu_.isAnimatingClose()) {
            const DrawList::ScopedOverlayGroup group(out, DrawList::OverlayLayer::Menu);
            safarium::finishDarkPopover(menuContext, out, first);
        }
    }
    menu_.glassStyle = savedGlass;
    // The hover card always follows the tab underneath it.
    drawTabPreview(c, out, renderer);
    drawToolTip(overlay, out, renderer);
    for (auto i = overlayTextStart; i < out.texts.size(); ++i)
        out.texts[i].toolbarCoverage = c.windowActive || out.texts[i].color.w < .999f;
}

} // namespace safarium
