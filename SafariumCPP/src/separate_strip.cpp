#include "separate_strip.hpp"
#include "browser_settings.hpp"
#include "glass_button_style.hpp"
#include "safarium_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace safarium {
using namespace lg;
namespace {

bool valid(Rect r) { return r.w > 0 && r.h > 0; }
Vec4 clip(Rect r) { return {r.x, r.y, r.w, r.h}; }
bool same(Rect a, Rect b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

float safariSwitchCurve(float u) {
    constexpr float wt = 28.5f * 0.25f;
    const float denom = 1.f - (1.f + wt) * std::exp(-wt);
    const float x = wt * clampf(u, 0.f, 1.f);
    return clampf((1.f - (1.f + x) * std::exp(-x)) / denom, 0.f, 1.f);
}

std::string labelFor(const BrowserTab& tab) {
    const bool start = tab.address.empty() || tab.address.starts_with("safarium://");
    if (start) return "Start Page";
    if (!tab.title.empty()) return tab.title;
    auto host = BrowserSettingsStore::normalizeHost(tab.address);
    return host.empty() ? tab.address : host;
}

std::string fitLabel(Renderer& renderer, const std::string& text, float width, FontWeight weight) {
    constexpr float size = 12.5f;
    if (width <= 0) return {};
    if (renderer.measureTextWidth(text, size, weight) <= width) return text;
    if (renderer.measureTextWidth("…", size, weight) > width) return {};
    size_t end = 0;
    while (end < text.size()) {
        size_t next = end + 1;
        while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xc0) == 0x80) ++next;
        if (renderer.measureTextWidth(text.substr(0, next) + "…", size, weight) > width) break;
        end = next;
    }
    return text.substr(0, end) + "…";
}

} // namespace

void SeparateStrip::layout(Rect bounds, BrowserToolbar& toolbar) {
    reduced_ = toolbar.reducedMotion();
    if (reduced_) reorderLift_.reset();
    if (!valid(bounds) || toolbar.tabs.empty()) {
        updateHover(-1);
        cancelDrag();
        bounds_ = track_ = {};
        slots_.clear(); targets_.clear(); order_.clear(); dropOrigins_.clear();
        return;
    }
    bounds.h = std::min(bounds.h, kHeight);
    const bool resized = !same(bounds_, bounds);
    bounds_ = bounds;
    const float inset = std::min(kHorizontalInset, bounds.w * .5f);
    track_ = {bounds.x + inset, bounds.y, std::max(0.f, bounds.w - inset * 2), std::min(kTrackHeight, bounds.h)};
    if (!valid(track_)) {
        updateHover(-1); cancelDrag(); slots_.clear(); targets_.clear(); order_.clear(); dropOrigins_.clear();
        return;
    }
    const bool countChanged = order_.size() != toolbar.tabs.size();
    if (countChanged) {
        updateHover(-1);
        cancelDrag();
        switchDeparting_ = -1;
        switchElapsed_ = kSwitchDuration;
        switchLastSelected_ = toolbar.selected;
        dropOrigins_.clear();
        reorderLift_.reset();
        externalDropIndex_ = -1;
        externalDropSlot_ = {};
        order_.resize(toolbar.tabs.size());
        std::iota(order_.begin(), order_.end(), 0);
        targets_.resize(order_.size());
        slots_.resize(order_.size());
        velocities_.assign(order_.size(), 0.f);
    }
    if (!countChanged && !resized && !dragging_ && switchLastSelected_ >= 0 &&
        switchLastSelected_ != toolbar.selected && toolbar.selected >= 0 &&
        toolbar.selected < int(slots_.size())) {
        if (!reduced_) {
            switchPillFrom_ = currentSelectionPill(switchLastSelected_);
            switchDeparting_ = switchLastSelected_;
            switchElapsed_ = 0.f;
        } else {
            switchDeparting_ = -1;
            switchElapsed_ = kSwitchDuration;
        }
    }
    switchLastSelected_ = toolbar.selected;
    if (resized && captured_) cancelDrag();
    retarget();
    if (resized || (reduced_ && !dragging_)) finishReflow();
    else if (countChanged) {
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (!valid(slots_[i])) slots_[i] = {targets_[i].x, targets_[i].y, 0, targets_[i].h};
        }
    }
    if (hovered_ >= int(slots_.size())) updateHover(-1);
}

void SeparateStrip::retarget() {
    if (order_.empty()) {
        externalDropSlot_ = {};
        return;
    }
    const bool hasGap = externalDropIndex_ >= 0 && !dragging_;
    const int gapIndex = hasGap ? std::clamp(externalDropIndex_, 0, int(order_.size())) : -1;
    const bool closingGap = detached() && order_.size() > 1;
    const int slotCount = int(order_.size()) + int(hasGap) - int(closingGap);
    const float width = track_.w / float(std::max(1, slotCount));
    int position = 0;
    for (int index : order_) {
        if (closingGap && index == pressed_) continue;
        if (position == gapIndex) ++position;
        targets_[index] = {track_.x + width * position++, track_.y, width, track_.h};
    }
    if (hasGap) externalDropSlot_ = {track_.x + width * float(gapIndex), track_.y, width, track_.h};
    else externalDropSlot_ = {};
}

void SeparateStrip::setExternalDrop(int insertionIndex) {
    if (!visible() || order_.empty()) return;
    const int clamped = std::clamp(insertionIndex, 0, int(order_.size()));
    if (externalDropIndex_ == clamped) return;
    externalDropIndex_ = clamped;
    retarget();
}

void SeparateStrip::clearExternalDrop() {
    if (externalDropIndex_ < 0) return;
    externalDropIndex_ = -1;
    retarget();
}

Rect SeparateStrip::externalDropSlotRect() const {
    return externalDropIndex_ >= 0 ? externalDropSlot_ : Rect{};
}

void SeparateStrip::beginDropReflow(std::vector<Rect> fromSlots, int insertedIndex, Rect incomingStart) {
    if (targets_.empty()) return;
    reorderLift_.reset();
    if (reduced_) { finishReflow(); return; }
    slots_.resize(targets_.size());
    velocities_.assign(slots_.size(), 0.f);
    if (insertedIndex >= 0 && insertedIndex < int(targets_.size()) && fromSlots.size() + 1 == targets_.size()) {
        for (int i = 0; i < int(targets_.size()); ++i) {
            if (i < insertedIndex) slots_[i] = fromSlots[i];
            else if (i == insertedIndex) slots_[i] = valid(incomingStart) ? incomingStart : targets_[i];
            else slots_[i] = fromSlots[i - 1];
        }
        dropOrigins_ = slots_;
        dropDuration_ = Metrics::kCrossWindowTabDropDuration;
        dropElapsed_ = 0;
    } else if (fromSlots.size() == targets_.size()) {
        dropOrigins_.clear();
        slots_ = std::move(fromSlots);
    }
}

Rect SeparateStrip::currentSelectionPill(int selected) const {
    const Rect target = tabRect(selected);
    if (switchDeparting_ < 0 || switchElapsed_ >= kSwitchDuration || !valid(switchPillFrom_) || !valid(target))
        return target;
    const float t = safariSwitchCurve(switchElapsed_ / kSwitchDuration);
    return {lerpf(switchPillFrom_.x, target.x, t), lerpf(switchPillFrom_.y, target.y, t),
            lerpf(switchPillFrom_.w, target.w, t), lerpf(switchPillFrom_.h, target.h, t)};
}

void SeparateStrip::tick(float dt) {
    if (!visible() || dt <= 0) return;
    if (reduced_) {
        switchDeparting_ = -1;
        switchElapsed_ = kSwitchDuration;
    } else if (switchDeparting_ >= 0) {
        switchElapsed_ = std::min(kSwitchDuration, switchElapsed_ + dt);
        if (switchElapsed_ >= kSwitchDuration) switchDeparting_ = -1;
    }
    if (dragging_) {
        if (reduced_) drag_.elapsed = drag_.outside ? 1.f : 0.f;
        else drag_.tick(dt);
    }
    if (dragging_ || dropOrigins_.size() != slots_.size()) dropOrigins_.clear();
    if (reduced_) {
        dropOrigins_.clear();
        for (int i = 0; i < int(slots_.size()); ++i)
            if (!dragging_ || i != pressed_) slots_[i] = targets_[i];
    } else if (!dropOrigins_.empty()) {
        dropElapsed_ = std::min(dropDuration_, dropElapsed_ + dt);
        const float t = Metrics::tabReflowProgress(dropElapsed_, dropDuration_);
        for (size_t i = 0; i < slots_.size(); ++i) {
            const auto a = dropOrigins_[i];
            const auto b = targets_[i];
            slots_[i] = {lerpf(a.x,b.x,t),lerpf(a.y,b.y,t),lerpf(a.w,b.w,t),lerpf(a.h,b.h,t)};
        }
        if (dropElapsed_ >= dropDuration_) finishReflow();
    } else {
        const float amount = 1 - std::exp(-std::min(dt, .1f) * 20.f);
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (dragging_ && int(i) == pressed_) continue;
            auto& r = slots_[i];
            const auto target = targets_[i];
            auto move = [&](float a, float b) { return std::abs(a - b) < .1f ? b : lerpf(a, b, amount); };
            Metrics::stepTabPosition(r.x, velocities_[i], target.x, dt, false);
            r = {r.x, move(r.y,target.y), move(r.w,target.w), move(r.h,target.h)};
        }
    }
    reorderLift_.tick(dt, dragging_ || !dropOrigins_.empty());
    const float target = hovered_ >= 0 ? 1.f : 0.f;
    hoverOpacity_ = lerpf(hoverOpacity_, target, 1 - std::exp(-dt * 25.f));
}

Rect SeparateStrip::tabRect(int index) const {
    return index >= 0 && index < int(slots_.size()) ? slots_[index] : Rect{};
}
int SeparateStrip::tabAt(Vec2 point) const {
    if (!visible() || !track_.contains(point)) return -1;
    if (dragging_ || !dropOrigins_.empty()) {
        auto covers = [&](int index) { return valid(tabRect(index)) && tabRect(index).contains(point); };
        if (dragging_ && covers(pressed_)) return pressed_;
        const int front = reorderLift_.landingWhere(covers, dragging_ ? -1 : switchLastSelected_);
        if (front >= 0) return front;
    }
    for (auto index : order_) if (valid(tabRect(index)) && tabRect(index).contains(point)) return index;
    return -1;
}
Rect SeparateStrip::closeRect(int index) const {
    const auto r = tabRect(index);
    return r.w >= 28 ? Rect{r.x + 6, r.y + std::floor((r.h - 18) * .5f), 18, 18} : Rect{};
}
void SeparateStrip::updateHover(int index) {
    if (index == hovered_) return;
    if (hovered_ >= 0 && onHoverChanged) onHoverChanged(hovered_, tabRect(hovered_), false);
    hovered_ = index;
    if (hovered_ >= 0 && onHoverChanged) onHoverChanged(hovered_, tabRect(hovered_), true);
}
void SeparateStrip::cancelDrag(int landing) {
    if (dragging_ && (!drag_.outside || landing < 0) && !reduced_) {
        reorderLift_.land(landing >= 0 ? landing : pressed_, pressed_);
        dropOrigins_ = slots_;
        dropDuration_ = Metrics::kTabReflowDuration;
        dropElapsed_ = 0;
    }
    drag_ = {};
    captured_ = dragging_ = false;
    pressed_ = -1;
    closePressed_ = audioPressed_ = -1;
    if (!order_.empty()) {
        std::iota(order_.begin(), order_.end(), 0);
        retarget();
    }
}

void SeparateStrip::updateDrag(BrowserToolbar& toolbar) {
    if (!dragging_ || pressed_ < 0 || pressed_ >= int(toolbar.tabs.size())) return;
    const bool wasOutside = drag_.outside;
    drag_.outside = drag_.preview = toolbar.tabs.size() == 1 || tabOutsideStrip(track_, pointer_, wasOutside);
    if (reduced_) drag_.elapsed = drag_.outside ? 1.f : 0.f;
    if (wasOutside != drag_.outside) retarget();
    const float width = dragOrigin_.w;
    const float x = clampf(dragOrigin_.x + pointer_.x - pressOrigin_.x, track_.x, std::max(track_.x, track_.right() - width));
    slots_[pressed_] = {x, track_.y, width, track_.h};
    if (drag_.outside || order_.size() < 2) return;
    const auto fromIt = std::find(order_.begin(), order_.end(), pressed_);
    if (fromIt == order_.end()) return;
    const int from = int(fromIt - order_.begin());
    const bool pinned = toolbar.tabs[pressed_].pinned;
    int to = from;
    // Reference: moving past a neighbor's midpoint, with two points of hysteresis.
    for (int i = from - 1; i >= 0; --i) {
        const int neighbor = order_[i];
        if (toolbar.tabs[neighbor].pinned != pinned) break;
        if (slots_[pressed_].x < targets_[neighbor].center().x - 2) to = i;
        else break;
    }
    if (to == from) for (int i = from + 1; i < int(order_.size()); ++i) {
        const int neighbor = order_[i];
        if (toolbar.tabs[neighbor].pinned != pinned) break;
        if (slots_[pressed_].right() > targets_[neighbor].center().x + 2) to = i;
        else break;
    }
    if (to != from) {
        order_.erase(order_.begin() + from);
        order_.insert(order_.begin() + to, pressed_);
        retarget();
    }
}

bool SeparateStrip::input(const InputEvent& e, BrowserToolbar& toolbar) {
    using E = InputEvent;
    if (!visible() || toolbar.tabs.empty()) return false;
    if (e.type == E::Cancel || e.type == E::FocusLost) {
        const bool consumed = captured_;
        updateHover(-1); cancelDrag();
        return consumed;
    }
    if (e.type == E::PointerLeave) {
        updateHover(-1);
        return captured_;
    }
    if (e.type == E::KeyDown) {
        if (e.keyCode != KeyCode::Escape || !captured_) return false;
        cancelDrag();
        updateHover(-1);
        return true;
    }
    pointer_ = {e.x, e.y};
    const auto index = tabAt(pointer_);
    const bool inside = track_.contains(pointer_);
    if (e.type == E::MouseMove) {
        if (captured_) {
            if (closePressed_ >= 0 || audioPressed_ >= 0) return true;
            if (!dragging_ && startsTabDrag(track_, pressOrigin_, pointer_, false, toolbar.tabs.size() == 1)) {
                if (pressed_ != toolbar.selected && !shift_ && !command_) {
                    const int targetTab = pressed_;
                    const Vec2 curPtr = pointer_;
                    const Vec2 delta = curPtr - pressOrigin_;
                    const float dist = std::sqrt(delta.lenSq());
                    const Vec2 thresholdOrigin = dist > 5.f ? (pressOrigin_ + delta * (5.f / dist)) : pressOrigin_;
                    toolbar.select(targetTab);
                    layout(bounds_, toolbar);
                    captured_ = true;
                    pressed_ = targetTab;
                    pointer_ = curPtr;
                    pressOrigin_ = thresholdOrigin;
                    dragOrigin_ = tabRect(targetTab);
                }
                switchDeparting_ = -1;
                reorderLift_.begin(reduced_, pressed_);
                dragging_ = true;
                drag_.rowBreakaway = 0;
                drag_.maxRowPullX = 0;
                drag_.maxRowPullY = 0;
                velocities_.assign(slots_.size(), 0.f);
                updateHover(-1);
                toolbar.dismissTabPreview();
            }
            if (dragging_) updateDrag(toolbar);
            return true;
        }
        updateHover(index);
        return inside;
    }
    if (e.type == E::ContextMenu) {
        if (index < 0) return false;
        updateHover(-1); cancelDrag();
        toolbar.dismissTabPreview();
        toolbar.openTabContextMenu(index, pointer_);
        return true;
    }
    if (e.type == E::MiddleMouseDown) {
        if (index < 0) return false;
        updateHover(-1); cancelDrag();
        toolbar.dismissTabPreview();
        toolbar.closeTab(index);
        return true;
    }
    if (e.type == E::MouseDown) {
        if (index < 0) return false;
        updateHover(index);
        toolbar.dismissTabPreview();
        const auto close = closeRect(index);
        if (valid(close) && close.inset(-2).contains(pointer_)) {
            captured_ = true;
            closePressed_ = index;
            audioPressed_ = -1;
            pressed_ = -1;
            return true;
        }
        const auto tabR = tabRect(index);
        if (index < int(toolbar.tabs.size()) && toolbar.tabs[index].pageIndicator &&
            tabR.w >= 54 && std::abs(pointer_.x - (tabR.right() - 15.f)) <= 10) {
            captured_ = true;
            audioPressed_ = index;
            closePressed_ = -1;
            pressed_ = -1;
            return true;
        }
        captured_ = true;
        closePressed_ = -1;
        audioPressed_ = -1;
        pressed_ = index;
        pressOrigin_ = pointer_;
        dragOrigin_ = tabRect(index);
        shift_ = e.shift;
        command_ = e.cmd || e.ctrl;
        return true;
    }
    if (e.type == E::MouseUp && captured_) {
        if (audioPressed_ >= 0) {
            const int targetAudio = audioPressed_;
            const auto tabR = tabRect(targetAudio);
            audioPressed_ = -1;
            cancelDrag();
            if (targetAudio >= 0 && targetAudio < int(toolbar.tabs.size()) &&
                toolbar.tabs[targetAudio].pageIndicator && tabR.w >= 54 &&
                std::abs(pointer_.x - (tabR.right() - 15.f)) <= 12) {
                if (toolbar.onAction) toolbar.onAction(BrowserToolbar::Action::Audio, targetAudio);
            }
            return true;
        }
        if (closePressed_ >= 0) {
            const int targetClose = closePressed_;
            const auto close = closeRect(targetClose);
            cancelDrag();
            if (valid(close) && close.inset(-2).contains(pointer_) &&
                targetClose >= 0 && targetClose < int(toolbar.tabs.size())) {
                updateHover(-1);
                toolbar.closeTab(targetClose);
            }
            layout(bounds_, toolbar);
            return true;
        }
        const int from = pressed_;
        if (dragging_ && from >= 0 && from < int(toolbar.tabs.size())) {
            updateDrag(toolbar);
            const auto it = std::find(order_.begin(), order_.end(), from);
            const int to = it == order_.end() ? from : int(it - order_.begin());
            const bool detach = drag_.outside;
            // Remap slot geometry into the committed model's final order so the
            // neighboring pills settle in place instead of jumping back first.
            std::vector<Rect> movedSlots;
            for (auto i : order_) movedSlots.push_back(slots_[i]);
            slots_ = std::move(movedSlots);
            cancelDrag(to);
            toolbar.moveTab(from, to);
            // The selection follows its tab through a reorder. Starting a
            // separate switch here would put the pill on the old index.
            switchLastSelected_ = toolbar.selected;
            switchDeparting_ = -1;
            if (detach && toolbar.onTabDetach) toolbar.onTabDetach(to, pointer_);
        } else {
            const bool range = shift_, toggle = command_;
            cancelDrag();
            if (from == index && index >= 0 && index < int(toolbar.tabs.size())) {
                if ((range || toggle) && toolbar.tabs.size() >= 2) toolbar.modifyTabSelection(index, range);
                else toolbar.select(index);
            }
        }
        updateHover(-1);
        layout(bounds_, toolbar);
        return true;
    }
    return inside && (e.type == E::MouseUp || e.type == E::MiddleMouseUp);
}

void SeparateStrip::drawSlot(const ElementContext& ctx, DrawList& out, Renderer& renderer,
                             BrowserToolbar& toolbar, int index, bool raised, Rect floating) {
    const auto r = valid(floating) ? floating : tabRect(index);
    if (!valid(r) || index < 0 || index >= int(toolbar.tabs.size())) return;
    const auto& tab = toolbar.tabs[index];
    const bool current = index == toolbar.selected;
    const bool pressedOrDragged = (captured_ && pressed_ == index) || raised;
    const bool hover = (index == hovered_ && !dragging_) || pressedOrDragged;
    const float hoverAmt = pressedOrDragged ? 1.f : hoverOpacity_;
    const bool marked = toolbar.multiSelection().contains(index);
    const bool dark = ctx.darkMode;
    const auto radius = std::min(r.w,r.h)*.5f;
    // Fit the label in the same pre-scaled bounds as the glass. Clip all
    // artwork too, including favicon images supplied by the page.
    const Rect contentClip = valid(floating) ? r.inset(std::min(3.f, r.w * .25f), 0.f) : track_;
    const ScopedPopoverTransform contain(out, {{}, 1.f, 1.f}, contentClip);
    const auto tabClip = clip(contentClip);
    auto& fills = raised ? out.uiOverlayRects : out.uiMainRects;
    const int tier = raised ? 2 : 1;
    if (marked) {
        auto accent = themeFor(ctx).accentBlue;
        auto border = accent;
        accent.w = dark ? .28f : .16f; border.w = dark ? .68f : .52f;
        fills.push_back(makeRectCmd(ctx,r,radius,accent,border,1,{},0,0,tabClip));
    } else if (!raised && !current && hover) {
        fills.push_back(makeRectCmd(ctx,r,radius,toolbarInk(ctx,(dark ? .08f : .055f)*hoverAmt),{},0,{},0,0,tabClip));
    }
    const auto close = valid(floating) && r.w >= 28 ? Rect{r.x + 6, r.center().y - 9, 18, 18} : closeRect(index);
    const auto cy = r.center().y;
    if (!raised && hover && valid(close)) {
        const bool closeHover = close.inset(-2).contains(pointer_);
        const float closeTint = closePressed_ == index ? (dark ? .24f : .16f) : (dark ? .14f : .085f);
        if (closeHover) fills.push_back(makeRectCmd(ctx,close,9,toolbarInk(ctx,closeTint),{},0,{},0,0,tabClip));
        putTextCmd(ctx,out,"sf:xmark",close.center().x,close.center().y,9.5f,FontWeight::Semibold,
                   toolbarInk(ctx,(closeHover ? dark ? .94f : .84f : dark ? .56f : .46f)*hoverOpacity_),1,tier,tabClip);
    }
    const bool start = tab.address.empty() || tab.address.starts_with("safarium://");
    const auto weight = current ? FontWeight::Medium : FontWeight::Regular;
    const float iconSize = std::min(14.0f, r.w);
    const bool hasAudio = bool(tab.pageIndicator) && r.w >= 54;
    const float left = r.x + 28, right = r.right() - (hasAudio ? 26.f : 14.f);
    const float titleRoom = right - left - iconSize - 6;
    const auto label = fitLabel(renderer,labelFor(tab),titleRoom,weight);
    const float labelWidth = label.empty() ? 0 : renderer.measureTextWidth(label,12.5f,weight);
    const float contentWidth = iconSize + (label.empty() ? 0 : 6+labelWidth);
    const float x = titleRoom > 0 ? clampf(r.center().x - contentWidth*.5f,left,std::max(left,right-contentWidth)) : r.center().x-iconSize*.5f;
    const auto color = toolbarInk(ctx,current ? (dark ? .95f : .88f) : (dark ? .68f : .60f));
    Rect icon{x,cy-iconSize*.5f,iconSize,iconSize};
    if (!start && tab.favicon) {
        if (!raised) drawToolbarArtwork(ctx,out,tab.favicon,icon,1,current ? 1.f : 0.f);
        else {
            DrawList lifted;
            drawToolbarArtwork(ctx,lifted,tab.favicon,icon,1,current ? 1.f : 0.f);
            for (auto& image : lifted.images) {
                image.style.layer = ImageLayer::Overlay;
                image.afterRects += out.uiOverlayRects.size();
                out.images.push_back(std::move(image));
            }
            for (auto& shape : lifted.uiMainRects) out.uiOverlayRects.push_back(shape);
            for (auto& label : lifted.texts) { label.tier=2; out.texts.push_back(std::move(label)); }
        }
    } else {
        auto iconInk = color; iconInk.w *= .75f;
        putTextCmd(ctx,out,start ? "sf:star" : "sf:globe",icon.center().x,cy,std::min(12.f,iconSize),FontWeight::Regular,iconInk,1,tier,tabClip);
    }
    if (!label.empty()) putTextCmd(ctx,out,label,icon.right()+6,cy,12.5f,weight,color,0,tier,tabClip);
    if (hasAudio && audioPressed_ == index && r.contains(pointer_) && std::abs(pointer_.x - (r.right() - 15.f)) <= 10)
        fills.push_back(makeRectCmd(ctx, {r.right() - 25, cy - 10, 20, 20}, 10,
                                    toolbarInk(ctx, dark ? .20f : .125f), {}, 0, {}, 0, 0, tabClip));
    if (hasAudio) {
        const size_t t0 = out.texts.size();
        tab.pageIndicator(ctx, out, {r.right() - 15.f - 9.f, cy - 9.f, 18.f, 18.f}, 1.f);
        if (raised) for (size_t ti = t0; ti < out.texts.size(); ++ti) out.texts[ti].tier = 2;
    }
}

void SeparateStrip::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, BrowserToolbar& toolbar) {
    if (!visible() || !valid(track_) || order_.size() != toolbar.tabs.size()) return;
    const bool dark = ctx.darkMode;
    const auto radius = std::min(track_.w, track_.h)*.5f;
    if (refractiveGlass) {
        // Seed the recessed track underneath the live active pill glass.
        drawTabTrack(ctx, out, track_);
        const auto tint = hdrDisabled && dark ? Vec4::rgba(.24f,.24f,.27f,.36f) :
            Vec4::rgba(0,0,0,hdrDisabled ? .085f : dark ? .22f : .06f);
        auto glass = makeGlassCmd(ctx,track_,radius,GlassVariant::Regular,tint,clip(bounds_));
        glass.shadowAlpha = 0;
        out.glassMain.push_back(glass);
        if (hdrDisabled) out.uiMainRects.push_back(makeRectCmd(ctx,track_,radius,{},toolbarInk(ctx,dark ? .16f : .12f),.5f));
    } else {
        const auto firstTrack = out.glassMain.size();
        drawTabTrack(ctx, out, track_);
        if (ctx.darkMode && ctx.frostedToolbar && !ctx.custom && out.glassMain.size() > firstTrack)
            out.glassMain.back().fillColor = Vec4::hex(0xffffff, .085f);
    }
    const auto active = currentSelectionPill(toolbar.selected);
    const int landing = !dragging_ && !dropOrigins_.empty() ? toolbar.selected : -1;
    const bool switching = switchDeparting_ >= 0 && switchElapsed_ < kSwitchDuration;
    const float swEase = switching ? safariSwitchCurve(switchElapsed_ / kSwitchDuration) : 1.f;
    // Thin separators smoothly fade out/in on either side of the selected/departing tab.
    for (size_t i=1;i<order_.size();++i) {
        const int left=order_[i-1], right=order_[i];
        if (left==hovered_ || right==hovered_) continue;
        const bool nextSel = (left==toolbar.selected || right==toolbar.selected);
        const bool nextDep = switching && (left==switchDeparting_ || right==switchDeparting_);
        float divAlpha = 1.f;
        if (nextSel && !switching) continue;
        if (nextSel) divAlpha = 1.f - swEase;
        else if (nextDep) divAlpha = swEase;
        if (divAlpha <= 0.004f) continue;
        const float x = std::round(tabRect(right).x);
        if (reorderLift_.landingWhere([&](int index) {
            const auto cover = tabRect(index);
            return x > cover.x && x < cover.right();
        }, landing) >= 0) continue;
        const float y = track_.y + std::floor((track_.h - 14)*.5f);
        out.uiMainRects.push_back(makeRectCmd(ctx,{x,y,1,14},0,toolbarInk(ctx,(dark ? .16f : .12f) * divAlpha),{},0,{},0,0,clip(track_)));
    }
    const auto selectionStyle = safarium::darkTabSelectionStyle(ctx);
    auto pill = [&](int index, Rect r) {
        if (!valid(r)) return;
        const float scale = reorderLift_.landingScale(index);
        const ScopedPopoverTransform settle(out, {r.center(), scale, 1.f});
        const auto firstGlass = out.glassMain.size();
        drawTabSurface(ctx, out, tabLiftBounds(r.inset(2.5f, 3.f), scale), !dragging_ && hovered_ == index, false, false,
                       toolbar.tabs[index].address.empty(), selectionStyle, false, false, clip(track_));
        if (out.glassMain.size() > firstGlass) {
            auto& tab = out.glassMain.back();
            const float landing = reorderLift_.landingProgress(index);
            if (!dragging_ && landing == 0.f) toolbar.rememberTabColor(tab);
            if (landing > 0.f) {
                const auto restColor = tab.tintColor.w > 0.f ? tab.tintColor : tab.fillColor;
                tintDraggedTab(ctx, tab, landing, restColor);
                tab.fillColor.w *= 1.f - landing;
            }
        }
    };
    if (!dragging_ || pressed_ != toolbar.selected) pill(toolbar.selected, active);
    if (captured_ && pressed_ >= 0 && pressed_ != toolbar.selected && !dragging_)
        pill(pressed_, tabRect(pressed_));
    for (auto index : order_) {
        if (dragging_ && index == pressed_) continue;
        const auto exposed = reorderLift_.landingClip(index, tabRect(index), [this](int n) { return tabRect(n); }, landing);
        const float scale = reorderLift_.landingScale(index);
        const ScopedPopoverTransform settle(out, {tabRect(index).center(), scale, 1.f}, exposed);
        drawSlot(ctx, out, renderer, toolbar, index, false, scale > 1.f ? tabLiftBounds(tabRect(index), scale) : Rect{});
    }
    if (dragging_ && pressed_ >= 0 && pressed_ < int(slots_.size())) {
        if (drag_.outside || drag_.progress() > 0) {
            const Rect card = drag_.frame(dragOrigin_, track_, pressOrigin_, pointer_);
            toolbar.drawDetachedTab(ctx, out, renderer, pressed_, pointer_, card, drag_.progress(), reorderLift_.scale(),
                [&](DrawList& layer, Rect box) {
                    const Rect face{box.x - 2.5f, box.center().y - 16.f, box.w + 5.f, 32.f};
                    drawSlot(ctx, layer, renderer, toolbar, pressed_, true, face);
                });
        } else {
            const auto card = tabRect(pressed_).inset(2.5f, 3.f);
            const ScopedPopoverTransform lift(out, {card.center(), reorderLift_.scale(), 1.f});
            drawReorderingTabGlass(ctx, out, tabLiftBounds(card, reorderLift_.scale()),
                                   reduced_ ? 1.f : reorderLift_.progress(), toolbar.restingTabColor_);
            drawSlot(ctx, out, renderer, toolbar, pressed_, true, tabLiftBounds(tabRect(pressed_), reorderLift_.scale()));
        }
    }
    toolbar.drawExternalTab(ctx, out, renderer, track_, externalDropSlotRect());
}

} // namespace safarium
