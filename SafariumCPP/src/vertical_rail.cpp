#include "vertical_rail.hpp"
#include "scroll_units.hpp"
#include "glass_button_style.hpp"
#include "safarium_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace safarium {
using namespace lg;
namespace {

constexpr float rowStride = VerticalRail::rowSize + VerticalRail::rowSpacing;
constexpr float firstRowInset = 10;

Vec4 clipRect(Rect r) {
    return {r.x, r.y, r.w, r.h};
}

float easeOut(float t) {
    t = clampf(t, 0.f, 1.f);
    return 1 - (1 - t) * (1 - t) * (1 - t);
}

bool isStart(const BrowserTab& tab) {
    return tab.address.empty() || tab.address.starts_with("safarium://");
}

} // namespace

void VerticalRail::layout(Rect bounds, BrowserToolbar& toolbar) {
    reduced_ = toolbar.reducedMotion();
    if (reduced_) reorderLift_.reset();
    if (bounds.w <= 0 || bounds.h <= 0) {
        bounds_ = viewport_ = {};
        count_ = 0;
        rows_.clear();
        visualY_.clear();
        animationOriginY_.clear();
        identities_.clear();
        scroll_ = maxScroll_ = 0;
        hovered_ = -1;
        clearCapture();
        dismissPreview();
        suppressedPreview_ = -1;
        return;
    }

    const bool changedBounds = bounds_.x != bounds.x || bounds_.y != bounds.y ||
        bounds_.w != bounds.w || bounds_.h != bounds.h;
    bounds_ = bounds;
    const float top = std::max(bounds.y, Metrics::kToolbarHeight);
    viewport_ = {bounds.x, top, bounds.w, std::max(0.f, bounds.bottom() - top)};
    windowHeight_ = std::max(windowHeight_, bounds.bottom());
    bool changedModel = count_ != int(toolbar.tabs.size());
    if (changedModel || changedBounds) reorderLift_.reset();
    std::vector<uint64_t> ids;
    if (tabIdentity) {
        ids.reserve(toolbar.tabs.size());
        for (int i = 0; i < int(toolbar.tabs.size()); ++i) ids.push_back(tabIdentity(i));
        changedModel |= ids != identities_;
    }
    identities_ = std::move(ids);
    count_ = int(toolbar.tabs.size());
    previewAllowed_ = previewEnabled_ && toolbar.active() && toolbar.showTabPreviews &&
                      !toolbar.editing() && !toolbar.menuOpen() && !toolbar.customizing;
    const int prevSelected = selected_;
    if (!previewAllowed_ || selected_ != toolbar.selected || changedModel || changedBounds) {
        hovered_ = -1;
        dismissPreview();
    }
    if (!changedModel && !changedBounds && !dragging_ && prevSelected >= 0 && prevSelected != toolbar.selected &&
        toolbar.selected >= 0 && toolbar.selected < count_) {
        if (!reduced_) {
            switchPillFrom_ = currentSelectedSurface(prevSelected);
            switchActive_ = switchPillFrom_.w > 0.f && switchPillFrom_.h > 0.f;
            switchElapsed_ = 0.f;
        } else {
            switchActive_ = false;
            switchElapsed_ = kSwitchDuration;
        }
    } else if (changedModel || changedBounds) {
        switchActive_ = false;
        switchElapsed_ = kSwitchDuration;
    }
    selected_ = toolbar.selected;
    if (changedModel || changedBounds) {
        clearCapture();
        externalDropIndex_ = -1;
        externalDropSlot_ = {};
    }
    maxScroll_ = std::max(0.0f, 20.0f + rowStride * (count_ + (externalDropIndex_ >= 0 ? 1 : 0)) - viewport_.h);
    scroll_ = clampf(scroll_, 0, maxScroll_);
    if (changedModel || changedBounds || rows_.size() != static_cast<size_t>(count_) ||
        (reduced_ && rowAnimation_ < rowAnimationDuration_)) rebuildRows(false);
}

void VerticalRail::rebuildRows(bool animate) {
    rowAnimationDuration_ = .16f;
    rows_.resize(count_);
    const float size = std::min(rowSize, viewport_.w);
    const bool hasGap = externalDropIndex_ >= 0 && !dragging_;
    const int gapIndex = hasGap ? std::clamp(externalDropIndex_, 0, count_) : -1;
    for (int index = 0; index < count_; ++index) {
        int position = dragging_ && dragOrder_.size() == static_cast<size_t>(count_) ? dragOrder_[index] : index;
        const int shifted = index + (hasGap && index >= gapIndex ? 1 : 0);
        rows_[position] = {viewport_.center().x - size / 2, viewport_.y + firstRowInset + shifted * rowStride - scroll_,
                           size, rowSize};
    }
    if (hasGap) {
        externalDropSlot_ = {viewport_.center().x - size / 2, viewport_.y + firstRowInset + gapIndex * rowStride - scroll_,
                             size, rowSize};
    } else {
        externalDropSlot_ = {};
    }
    if (reduced_ || !animate || visualY_.size() != rows_.size()) {
        visualY_.resize(rows_.size());
        for (size_t i = 0; i < rows_.size(); ++i) visualY_[i] = rows_[i].y;
        animationOriginY_ = visualY_;
        rowAnimation_ = .16f;
    } else {
        animationOriginY_ = visualY_;
        rowAnimation_ = 0;
    }
}

void VerticalRail::setExternalDrop(int insertionIndex) {
    if (viewport_.w <= 0 || viewport_.h <= 0 || count_ <= 0) return;
    const int clamped = std::clamp(insertionIndex, 0, count_);
    if (externalDropIndex_ == clamped) return;
    reorderLift_.reset();
    externalDropIndex_ = clamped;
    maxScroll_ = std::max(0.0f, 20.0f + rowStride * (count_ + 1) - viewport_.h);
    rebuildRows(true);
}

void VerticalRail::clearExternalDrop() {
    if (externalDropIndex_ < 0) return;
    externalDropIndex_ = -1;
    maxScroll_ = std::max(0.0f, 20.0f + rowStride * count_ - viewport_.h);
    scroll_ = clampf(scroll_, 0, maxScroll_);
    rebuildRows(true);
}

Rect VerticalRail::externalDropSlotRect() const {
    return externalDropIndex_ >= 0 ? externalDropSlot_ : Rect{};
}

void VerticalRail::beginDropReflow(std::vector<float> fromVisualY, int insertedIndex, float incomingStartY) {
    if (rows_.empty() || reduced_) return;
    if (insertedIndex >= 0 && insertedIndex < int(rows_.size()) && fromVisualY.size() + 1 == rows_.size()) {
        reorderLift_.reset();
        visualY_.resize(rows_.size());
        for (int i = 0; i < int(rows_.size()); ++i) {
            if (i < insertedIndex) visualY_[i] = fromVisualY[i];
            else if (i == insertedIndex) visualY_[i] = incomingStartY >= 0.f ? incomingStartY : rows_[i].y;
            else visualY_[i] = fromVisualY[i - 1];
        }
        animationOriginY_ = visualY_;
        rowAnimation_ = 0;
        rowAnimationDuration_ = Metrics::kCrossWindowTabDropDuration;
    } else if (fromVisualY.size() == rows_.size()) {
        visualY_ = std::move(fromVisualY);
        animationOriginY_ = visualY_;
        rowAnimation_ = 0;
        rowAnimationDuration_ = .16f;
    }
}

Rect VerticalRail::tabRect(int index) const {
    if (index < 0 || index >= int(rows_.size()) || viewport_.h <= 0) return {};
    auto row = rows_[index];
    if (row.bottom() <= viewport_.y || row.y >= viewport_.bottom()) return {};
    return row;
}

Rect VerticalRail::visualRow(int index) const {
    if (index < 0 || index >= int(rows_.size())) return {};
    auto row = rows_[index];
    if (dragging_ && index == pressed_) {
        if (detached_) return {};
        row.y = dragY_;
    } else if (index < int(visualY_.size())) row.y = visualY_[index];
    if (row.bottom() <= viewport_.y || row.y >= viewport_.bottom()) return {};
    return row;
}

int VerticalRail::hit(Vec2 point) const {
    if (!viewport_.contains(point)) return -1;
    auto covers = [&](int index) { return visualRow(index).contains(point); };
    if (dragging_ && covers(pressed_)) return pressed_;
    const int front = reorderLift_.landingWhere(covers, dragging_ ? -1 : selected_);
    if (front >= 0) return front;
    for (int i = int(rows_.size()) - 1; i >= 0; --i)
        if (visualRow(i).contains(point)) return i;
    return -1;
}

void VerticalRail::clearCapture() {
    const bool hadDrag = dragging_;
    capture_ = Capture::none;
    pressed_ = -1;
    dragging_ = detached_ = modified_ = range_ = false;
    dragOrder_.clear();
    if (hadDrag) rebuildRows(false);
}

void VerticalRail::dismissPreview() {
    const auto row = hit(pointer_);
    if (row >= 0) suppressedPreview_ = row;
    previewTab_ = pendingPreview_ = -1;
    previewFrame_ = {};
    pendingTime_ = exitTime_ = 0;
    glideTime_ = .15f;
}

void VerticalRail::setPreviewEnabled(bool enabled) {
    previewEnabled_ = enabled;
    if (!enabled) dismissPreview();
}

Rect VerticalRail::previewTarget(int index) const {
    const auto row = visualRow(index);
    if (row.w <= 0) return {};
    const float w = std::min(276.0f, windowWidth_ - 20);
    const float h = std::min(224.0f, windowHeight_ - 20);
    return {clampf(bounds_.right() + 4, 10, std::max(10.f, windowWidth_ - w - 10)),
            clampf(std::round(row.center().y - h / 2), 10, std::max(10.f, windowHeight_ - h - 10)), w, h};
}

Rect VerticalRail::closePreviewRect() const {
    if (count_ < 2 || previewFrame_.w <= 0) return {};
    return {previewFrame_.right() - 36, previewFrame_.bottom() - 42, 24, 24};
}

void VerticalRail::updatePreview(float dt) {
    if (!previewAllowed_ || !previewEnabled_ || dragging_ || capture_ != Capture::none) {
        if (capture_ != Capture::preview && capture_ != Capture::previewClose) dismissPreview();
        return;
    }
    if (previewTab_ >= 0 && (visualRow(previewTab_).w <= 0 || previewTab_ >= count_)) dismissPreview();
    int candidate = hit(pointer_);
    if (candidate != suppressedPreview_) suppressedPreview_ = -1;
    if (candidate == suppressedPreview_) candidate = -1;
    if (candidate >= 0) {
        exitTime_ = 0;
        if (candidate == previewTab_) {
            pendingPreview_ = -1;
            pendingTime_ = 0;
        } else {
            if (pendingPreview_ != candidate) {
                pendingPreview_ = candidate;
                pendingTime_ = 0;
            }
            pendingTime_ += dt;
            if (pendingTime_ >= (previewTab_ >= 0 ? .04f : .12f)) {
                auto target = previewTarget(candidate);
                if (target.w > 0 && target.h > 60) {
                    previewOrigin_ = previewTab_ >= 0 ? previewFrame_ : target;
                    previewTab_ = candidate;
                    previewFrame_ = previewOrigin_;
                    glideTime_ = 0;
                }
                pendingPreview_ = -1;
                pendingTime_ = 0;
            }
        }
    } else {
        pendingPreview_ = -1;
        pendingTime_ = 0;
        if (previewTab_ >= 0 && previewFrame_.inset(-2).contains(pointer_)) exitTime_ = 0;
        else if (previewTab_ >= 0) {
            exitTime_ += dt;
            if (exitTime_ >= .14f) dismissPreview();
        }
    }
    if (previewTab_ >= 0) {
        auto target = previewTarget(previewTab_);
        glideTime_ = std::min(.15f, glideTime_ + dt);
        float t = easeOut(glideTime_ / .15f);
        previewFrame_ = {lerpf(previewOrigin_.x, target.x, t), lerpf(previewOrigin_.y, target.y, t),
                         lerpf(previewOrigin_.w, target.w, t), lerpf(previewOrigin_.h, target.h, t)};
    }
}

static Rect railTabSurface(Rect row);

Rect VerticalRail::currentSelectedSurface(int selectedIndex) const {
    if (selectedIndex < 0 || selectedIndex >= int(rows_.size())) return {};
    const Rect target = railTabSurface(visualRow(selectedIndex));
    if (!switchActive_ || switchElapsed_ >= kSwitchDuration || switchPillFrom_.w <= 0.f) return target;
    constexpr float wt = 28.5f * 0.25f;
    const float denom = 1.f - (1.f + wt) * std::exp(-wt);
    const float x = wt * clampf(switchElapsed_ / kSwitchDuration, 0.f, 1.f);
    const float t = clampf((1.f - (1.f + x) * std::exp(-x)) / denom, 0.f, 1.f);
    return {lerpf(switchPillFrom_.x, target.x, t), lerpf(switchPillFrom_.y, target.y, t),
            lerpf(switchPillFrom_.w, target.w, t), lerpf(switchPillFrom_.h, target.h, t)};
}

void VerticalRail::tick(float dt) {
    if (viewport_.w <= 0 || viewport_.h <= 0) return;
    if (reduced_) {
        switchActive_ = false;
        switchElapsed_ = kSwitchDuration;
    } else if (switchActive_) {
        switchElapsed_ = std::min(kSwitchDuration, switchElapsed_ + dt);
        if (switchElapsed_ >= kSwitchDuration) switchActive_ = false;
    }
    if (rowAnimation_ < rowAnimationDuration_) {
        rowAnimation_ = std::min(rowAnimationDuration_, rowAnimation_ + dt);
        const float x = rowAnimation_ / rowAnimationDuration_;
        const float t = rowAnimationDuration_ == Metrics::kCrossWindowTabDropDuration
            ? x * x * (3.f - 2.f * x) : easeOut(x);
        for (size_t i = 0; i < rows_.size(); ++i)
            visualY_[i] = lerpf(animationOriginY_[i], rows_[i].y, t);
    }
    reorderLift_.tick(dt, dragging_ || rowAnimation_ < rowAnimationDuration_);
    updatePreview(dt);
}

static Rect railTabSurface(Rect row) {
    const float w = std::min(row.w, 30.f);
    return {row.center().x - w / 2, row.center().y - 15, w, 30};
}

void VerticalRail::updateDrag(BrowserToolbar& toolbar) {
    if (pressed_ < 0 || pressed_ >= count_) return;
    detached_ = count_ == 1 || tabOutsideStrip(bounds_, pointer_, detached_);
    if (detached_) return;
    const float firstY = viewport_.y + firstRowInset - scroll_;
    const float lastY = firstY + std::max(0, count_ - 1) * rowStride;
    dragY_ = clampf(dragStartY_ + pointer_.y - pressOrigin_.y, firstY, lastY);
    auto dragged = std::find(dragOrder_.begin(), dragOrder_.end(), pressed_);
    if (dragged == dragOrder_.end()) return;
    int from = int(dragged - dragOrder_.begin());
    int to = from;
    const bool pinned = toolbar.tabs[pressed_].pinned;
    for (int i = from - 1; i >= 0; --i) {
        int other = dragOrder_[i];
        if (toolbar.tabs[other].pinned != pinned) continue;
        if (dragY_ < rows_[other].center().y - 2) to = i;
        else break;
    }
    if (to == from) {
        for (int i = from + 1; i < count_; ++i) {
            int other = dragOrder_[i];
            if (toolbar.tabs[other].pinned != pinned) continue;
            if (dragY_ + rowSize > rows_[other].center().y + 2) to = i;
            else break;
        }
    }
    if (to != from) {
        dragOrder_.erase(dragOrder_.begin() + from);
        dragOrder_.insert(dragOrder_.begin() + to, pressed_);
        rebuildRows(true);
    }
}

bool VerticalRail::input(const InputEvent& event, BrowserToolbar& toolbar) {
    if (viewport_.w <= 0 || viewport_.h <= 0) return false;
    using E = InputEvent;
    auto cancelReorder = [&] {
        std::vector<float> from;
        if (dragging_ && !detached_ && !reduced_ && pressed_ >= 0 && pressed_ < int(visualY_.size())) {
            from = visualY_;
            from[pressed_] = dragY_;
            reorderLift_.land(pressed_);
        }
        clearCapture();
        if (!from.empty()) beginDropReflow(std::move(from));
    };
    if (event.type == E::FocusLost || event.type == E::Cancel || event.type == E::PointerLeave) {
        hovered_ = -1;
        dismissPreview();
        if (event.type != E::PointerLeave || !dragging_) {
            pointer_ = {-1000, -1000};
            cancelReorder();
        }
        return false;
    }
    if (event.type == E::KeyDown) {
        bool cancelledDrag = capture_ != Capture::none && event.keyCode == KeyCode::Escape;
        dismissPreview();
        if (cancelledDrag) {
            cancelReorder();
        }
        return cancelledDrag;
    }
    pointer_ = {event.x, event.y};
    previewAllowed_ = previewEnabled_ && toolbar.active() && toolbar.showTabPreviews &&
        !toolbar.editing() && !toolbar.menuOpen() && !toolbar.customizing;
    if (toolbar.menuOpen() || toolbar.customizing) {
        clearCapture();
        dismissPreview();
        return false;
    }
    const int row = hit(pointer_);
    const bool inPreview = previewTab_ >= 0 && previewFrame_.contains(pointer_);
    const bool inRail = viewport_.contains(pointer_);

    if (event.type == E::Scroll) {
        if (!inRail) {
            dismissPreview();
            return false;
        }
        dismissPreview();
        scroll_ = clampf(scroll_ - event.dy * (scrollUsesPoints(event) ? 1.f : rowStride), 0, maxScroll_);
        rebuildRows(false);
        hovered_ = hit(pointer_);
        return true;
    }
    if (event.type == E::ContextMenu) {
        dismissPreview();
        if (row < 0) return false;
        toolbar.openTabContextMenu(row, pointer_);
        return true;
    }
    if (event.type == E::MouseDown || event.type == E::MiddleMouseDown) {
        if (inPreview) {
            pressed_ = previewTab_;
            capture_ = event.type == E::MiddleMouseDown || closePreviewRect().contains(pointer_)
                ? Capture::previewClose : Capture::preview;
            return true;
        }
        dismissPreview();
        if (row < 0) return false;
        if (event.type == E::MouseDown && row < int(toolbar.tabs.size()) &&
            toolbar.tabs[row].pageIndicator && !isStart(toolbar.tabs[row])) {
            const Rect circle = railTabSurface(visualRow(row));
            const Rect badgeR{circle.right() - 14.f, circle.bottom() - 14.f, 16.f, 16.f};
            if (badgeR.contains(pointer_)) {
                if (toolbar.onAction) toolbar.onAction(BrowserToolbar::Action::Audio, row);
                return true;
            }
        }
        capture_ = event.type == E::MiddleMouseDown ? Capture::middle : Capture::row;
        pressed_ = row;
        pressOrigin_ = pointer_;
        dragStartY_ = dragY_ = visualRow(row).y;
        range_ = event.shift;
        modified_ = range_ || event.cmd || event.ctrl;
        return true;
    }
    if (event.type == E::MouseMove) {
        hovered_ = row;
        if (capture_ == Capture::row && pressed_ >= 0) {
            if (!dragging_ && startsTabDrag(bounds_, pressOrigin_, pointer_, true, count_ == 1)) {
                if (pressed_ != toolbar.selected && !modified_) {
                    const int targetTab = pressed_;
                    const Vec2 curPtr = pointer_;
                    const Vec2 delta = curPtr - pressOrigin_;
                    const float dist = std::sqrt(delta.lenSq());
                    const Vec2 thresholdOrigin = dist > 5.f ? (pressOrigin_ + delta * (5.f / dist)) : pressOrigin_;
                    toolbar.select(targetTab);
                    layout(bounds_, toolbar);
                    capture_ = Capture::row;
                    pressed_ = targetTab;
                    pointer_ = curPtr;
                    pressOrigin_ = thresholdOrigin;
                    dragStartY_ = dragY_ = visualRow(targetTab).y;
                }
                switchActive_ = false;
                reorderLift_.begin(reduced_, pressed_);
                dragging_ = true;
                dismissPreview();
                dragOrder_.resize(count_);
                std::iota(dragOrder_.begin(), dragOrder_.end(), 0);
            }
            if (dragging_) updateDrag(toolbar);
            return true;
        }
        if (capture_ != Capture::none) return true;
        updatePreview(0);
        return inRail || inPreview;
    }
    if (event.type == E::MouseUp || event.type == E::MiddleMouseUp) {
        if (capture_ == Capture::none) return false;
        const int index = pressed_;
        const auto capture = capture_;
        const bool modified = modified_, range = range_;
        bool commitDetach = false;
        int to = index;
        if (dragging_ && capture == Capture::row) {
            updateDrag(toolbar);
            auto position = std::find(dragOrder_.begin(), dragOrder_.end(), index);
            if (position != dragOrder_.end()) to = int(position - dragOrder_.begin());
            commitDetach = detached_;
        }
        std::vector<float> from;
        if (dragging_ && !commitDetach && !reduced_ && dragOrder_.size() == visualY_.size()) {
            for (int i : dragOrder_) from.push_back(i == index ? dragY_ : visualY_[i]);
            reorderLift_.land(to, index);
        }
        const bool wasDragging = dragging_;
        const bool closePreview = inPreview && closePreviewRect().contains(pointer_);
        clearCapture();
        dismissPreview();
        if (index < 0 || index >= int(toolbar.tabs.size())) { rebuildRows(false); return true; }
        if (wasDragging) {
            if (to != index) toolbar.moveTab(index, to);
            // The selected tab changed index, not identity.
            selected_ = toolbar.selected;
            switchActive_ = false;
            if (commitDetach && toolbar.onTabDetach) {
                toolbar.onTabDetach(to, pointer_);
                if (rowAnimation_ >= rowAnimationDuration_) {
                    layout(bounds_, toolbar);
                    rebuildRows(false);
                }
            } else {
                layout(bounds_, toolbar);
                rebuildRows(false);
                if (!from.empty()) beginDropReflow(std::move(from));
            }
        } else if (capture == Capture::row && event.type == E::MouseUp && row == index) {
            if (modified && count_ >= 2) toolbar.modifyTabSelection(index, range);
            else toolbar.select(index);
        } else if (capture == Capture::middle && event.type == E::MiddleMouseUp && row == index && count_ > 1) {
            toolbar.closeTab(index);
        } else if (capture == Capture::preview && inPreview && event.type == E::MouseUp) {
            toolbar.select(index);
        } else if (capture == Capture::previewClose && inPreview && count_ > 1 &&
                   (event.type == E::MiddleMouseUp || closePreview)) {
            toolbar.closeTab(index);
        }
        return true;
    }
    return inRail;
}

void VerticalRail::drawRow(const ElementContext& c, DrawList& out, const BrowserToolbar& toolbar,
                           int index, Rect row, bool elevated) const {
    if (index < 0 || index >= int(toolbar.tabs.size()) || row.bottom() <= viewport_.y || row.y >= viewport_.bottom()) return;
    const auto& tab = toolbar.tabs[index];
    const Rect circle = railTabSurface(row);
    Vec4 fill{}, border{};
    float stroke = 0;
    const bool pressed = capture_ == Capture::row && index == pressed_;
    if (toolbar.multiSelection().contains(index)) {
        fill = Vec4::hex(0x0A84FF, c.darkMode ? .30f : .18f);
        border = Vec4::hex(0x0A84FF, c.darkMode ? .72f : .58f);
        stroke = 1.25f;
    } else if (elevated || pressed || index == hovered_) {
        fill = toolbarInk(c, c.darkMode ? .08f : .045f);
    }

    const Vec4 clip = clipRect(viewport_);
    const int tier = elevated ? 2 : 1;
    const float scale = elevated ? reorderLift_.scale() : reorderLift_.landingScale(index);
    const int landing = !dragging_ && rowAnimation_ < rowAnimationDuration_ ? toolbar.selected : -1;
    const auto exposed = elevated ? Rect{} :
        reorderLift_.landingClip(index, row, [this](int n) { return visualRow(n); }, landing, true);
    const ScopedPopoverTransform lift(out, {circle.center(), scale, 1.f}, exposed);
    if (elevated) {
        drawReorderingTabGlass(c, out, circle);
    } else if (pressed || (index == toolbar.selected && !toolbar.multiSelection().contains(index) && !switchActive_)) {
        drawTabSurface(c, out, circle, !dragging_ && index == hovered_, false, false,
                       isStart(tab), safarium::darkTabSelectionStyle(c), false, elevated, clip);
    } else if (fill.w > 0.f || stroke > 0.f) {
        auto& rects = elevated ? out.uiOverlayRects : out.uiMainRects;
        rects.push_back(makeRectCmd(c, circle, 15, fill, border, stroke, {}, 0, 0, clip));
    }
    const float size = std::min(16.f, row.w);
    Rect icon{row.center().x - size / 2, row.center().y - size / 2, size, size};
    if (tab.favicon && !isStart(tab) && icon.y >= viewport_.y && icon.bottom() <= viewport_.bottom()) {
        if (!elevated) {
            drawToolbarArtwork(c, out, tab.favicon, icon, 1, 0);
        } else {
            DrawList lifted;
            drawToolbarArtwork(c, lifted, tab.favicon, icon, 1, 0);
            const size_t baseRects = out.uiOverlayRects.size();
            for (auto& r : lifted.uiMainRects) out.uiOverlayRects.push_back(r);
            for (auto& img : lifted.images) {
                img.style.layer = ImageLayer::Overlay;
                img.afterRects += baseRects;
                out.images.push_back(std::move(img));
            }
            for (auto& txt : lifted.texts) { txt.tier = 2; out.texts.push_back(std::move(txt)); }
        }
    } else if (!tab.favicon || isStart(tab)) {
        putTextCmd(c, out, isStart(tab) ? "sf:star" : "sf:globe", row.center().x, row.center().y,
                   std::min(14.f, row.w), FontWeight::Regular, toolbarInk(c, c.darkMode ? .75f : .62f), 1, tier, clip);
    }
    if (tab.pageIndicator && !isStart(tab)) {
        const Rect badgeR{circle.right() - 12.f, circle.bottom() - 12.f, 13.f, 13.f};
        auto& badgeLayer = elevated ? out.uiOverlayRects : out.uiMainRects;
        badgeLayer.push_back(makeRectCmd(c, badgeR, 6.5f,
            c.darkMode ? Vec4::hex(0x252528, .94f) : Vec4::hex(0xFFFFFF, .96f),
            toolbarInk(c, .12f), .5f, {}, 0, 0, clip));
        const size_t t0 = out.texts.size();
        tab.pageIndicator(c, out, badgeR, 1.f);
        for (size_t ti = t0; ti < out.texts.size(); ++ti) {
            out.texts[ti].sizePt = 8.5f;
            out.texts[ti].clipRect = clip;
            if (elevated) out.texts[ti].tier = 2;
        }
    }
}

void VerticalRail::drawPreview(const ElementContext& c, DrawList& out, Renderer& renderer, BrowserToolbar& toolbar) const {
    if (!previewEnabled_ || !previewAllowed_ || previewTab_ < 0 || previewTab_ >= int(toolbar.tabs.size()) ||
        previewFrame_.w <= 0 || previewFrame_.h <= 60) return;
    ElementContext preview = c;
    if (preview.blackBackdrop) preview.darkMode = false;
    toolbar.drawPreviewCard(preview, out, renderer, previewTab_, previewFrame_, count_ > 1);
    if (count_ > 1) {
        auto close = closePreviewRect();
        auto center = close.center();
        putTextCmd(preview, out, "sf:xmark.circle.fill", center.x, center.y, 17, FontWeight::Regular,
                   toolbarInk(preview, close.contains(pointer_) ? .9f : .55f), 1, 2, {},
                   capture_ == Capture::previewClose && close.contains(pointer_) ? .88f : 1.f);
    }
}

void VerticalRail::draw(const ElementContext& c, DrawList& out, Renderer& renderer, BrowserToolbar& toolbar) {
    if (viewport_.w <= 0 || viewport_.h <= 0) return;
    windowWidth_ = c.vpW;
    windowHeight_ = c.vpH;
    if (switchActive_ && (!dragging_ || pressed_ != toolbar.selected) &&
        toolbar.selected >= 0 && toolbar.selected < count_ && !toolbar.multiSelection().contains(toolbar.selected)) {
        const Rect sliding = currentSelectedSurface(toolbar.selected);
        if (sliding.w > 0.f && sliding.h > 0.f) {
            drawTabSurface(c, out, sliding, false, false, false,
                           isStart(toolbar.tabs[toolbar.selected]), safarium::darkTabSelectionStyle(c),
                           false, false, clipRect(viewport_));
        }
    }
    for (int i = 0; i < count_ && i < int(rows_.size()); ++i) {
        if (dragging_ && i == pressed_) continue;
        drawRow(c, out, toolbar, i, visualRow(i), false);
    }
    if (dragging_ && pressed_ >= 0 && pressed_ < int(rows_.size()) && !detached_) {
        drawRow(c, out, toolbar, pressed_, visualRow(pressed_), true);
    }
    if (dragging_ && detached_)
        toolbar.drawSingleTabDragPreview(c, out, renderer, pressed_, pointer_);
    drawPreview(c, out, renderer, toolbar);
}

} // namespace safarium
