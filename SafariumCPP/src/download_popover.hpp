#pragma once
#include "download_status.hpp"
#include "glass_button_style.hpp"
#include "toolbar_menu_style.hpp"
#include <cctype>
#include <functional>
#include <optional>
#include <set>

namespace safarium {

class DownloadPopover {
  public:
    struct Entry {
        std::string name, detail;
        float progress = 1.0f;
        bool paused = false;
        std::string symbol = "lg:file.sheet";
        std::string path;
        std::function<void(bool)> setPaused;
        uint32_t id = 0;
        std::string url;
        int64_t receivedBytes = 0;
        int64_t totalBytes = 0;
        int percentComplete = -1;
        bool canceled = false;
        std::function<void()> cancel;
        std::function<void()> retry;
        std::function<void()> onResumeAttempt;
        // Restored downloads and exported PDFs don't have a Chromium ID.
        // Keep animation state on the row so it also follows those files.
        std::optional<float> visualY;
        float displayedProgress = -1.f;
        // A Chromium transfer ID is local to the originating browser
        // context. Rows in other windows retain the same owner.
        uint64_t sourceWindow = 0;
        double bytesPerSecond = 0;

        float fraction() const {
            if (totalBytes > 0) return lg::clampf(float(receivedBytes) / float(totalBytes), 0.f, 1.f);
            if (percentComplete >= 0) return lg::clampf(float(percentComplete) / 100.f, 0.f, 1.f);
            return lg::clampf(progress, 0.f, 1.f);
        }
    };

    float activeProgress(bool &outUnknownSize) const {
        outUnknownSize = false;
        int active = 0;
        float sum = 0.f;
        for (const auto &e : entries) {
            if (complete(e) || e.paused || e.canceled) continue;
            ++active;
            if (e.totalBytes <= 0 && e.percentComplete < 0) outUnknownSize = true;
            sum += e.fraction();
        }
        return active > 0 ? lg::clampf(sum / float(active), 0.f, 1.f) : -1.f;
    }

    lg::GlassStyleOverride glassStyle;
    std::vector<Entry> entries;
    std::function<void(int index, const std::string &action)> onAction;
    std::function<bool(const std::vector<std::string>& paths, const lg::Image& icon)> onDragFiles;

    int transferRow(uint64_t sourceWindow, uint32_t id) const {
        if (id) for (int i = 0; i < int(entries.size()); ++i)
            if (entries[i].sourceWindow == sourceWindow && entries[i].id == id) return i;
        return -1;
    }

    // Keep progress smoothing, selection, and drag state local to each
    // panel. A retry replaces the stopped item in its original position.
    void updateTransfer(Entry entry, uint32_t retryOf) {
        int row = transferRow(entry.sourceWindow, entry.id);
        if (row < 0) row = transferRow(entry.sourceWindow, retryOf);
        entry.visualY.reset();
        entry.displayedProgress = -1.f;
        if (row < 0) {
            prepend(std::move(entry));
            return;
        }
        entry.visualY = entries[row].visualY;
        if (entry.id == entries[row].id) entry.displayedProgress = entries[row].displayedProgress;
        entries[row] = std::move(entry);
    }

    // Apply a removal without dispatching another cancel or a second
    // remove action back to the window where the user initiated it.
    void eraseRow(int index) {
        if (!valid(index)) return;
        resetPress();
        if (open_) exiting_.push_back({entries[index], rowOffset(index), kRowHeight, 1.f});
        if (lift_.row == index) lift_ = {};
        else if (lift_.row > index) --lift_.row;
        if (menuRow_ == index) menu_.close();
        auto adjust = [index](int& row) {
            if (row == index) row = -1;
            else if (row > index) --row;
        };
        adjust(menuRow_);
        adjust(selected_);
        adjust(selectionAnchor_);
        std::set<int> remaining;
        for (int row : selectedRows_) if (row != index) remaining.insert(row > index ? row - 1 : row);
        selectedRows_.swap(remaining);
        hovered_ = lastHoverId_ = lastPressId_ = -1;
        entries.erase(entries.begin() + index);
        scrollTarget_ = lg::clampf(scrollTarget_, 0.f, maxScroll());
        scroll_ = lg::clampf(scroll_, 0.f, maxScroll());
        if (!open_) animHeight_.snap(targetHeight());
    }

    void prepend(Entry entry) {
        // A new transfer can arrive between pointer events or while a menu
        // is open. A release must never operate on the incoming file.
        resetPress();
        hovered_ = -1;
        if (lastHoverId_ >= PrimaryBase) ++lastHoverId_;
        if (lastPressId_ >= PrimaryBase) ++lastPressId_;
        if (lift_.row >= 0) ++lift_.row;
        if (menu_.isOpen() && menuRow_ >= 0) ++menuRow_;
        if (selected_ >= 0) ++selected_;
        if (selectionAnchor_ >= 0) ++selectionAnchor_;
        std::set<int> shifted;
        for (int row : selectedRows_) shifted.insert(row + 1);
        selectedRows_.swap(shifted);
        if (open_ && !entries.empty())
            entry.visualY = entries.front().visualY.value_or(0.f) - kRowHeight;
        entries.insert(entries.begin(), std::move(entry));
        rowsMoving_ = open_;
    }

    bool isOpen() const { return open_; }
    bool animating() const {
        return lift_.row >= 0 || reveal_.moving() ||
               (open_ && (rowsMoving_ || animHeight_.moving() || !exiting_.empty() || scroll_ != scrollTarget_));
    }
    void toggle() {
        if (open_)
            close();
        else {
            open_ = true;
            lift_ = {};
            clearSelection();
            hovered_ = -1;
            scroll_ = scrollTarget_ = 0.0f;
            exiting_.clear();
            animHeightInitialized_ = false;
            for (auto& entry : entries) {
                entry.visualY.reset();
                entry.displayedProgress = -1.f;
            }
            hoverLerp_ = pressLerp_ = 0.f;
            lastHoverId_ = lastPressId_ = -1;
        }
    }
    void close() {
        open_ = false;
        clearMotion_ = {};
        menu_.close();
        menuRow_ = -1;
        resetPress();
        hovered_ = -1;
    }
    void layout(lg::Vec2 anchor, float vpW, float vpH) {
        if (viewport_.x != vpW || viewport_.y != vpH) {
            clearMotion_ = {};
            menu_.close();
            resetPress();
        }
        anchor_ = anchor;
        viewport_ = {std::max(0.0f, vpW), std::max(0.0f, vpH)};
        scrollTarget_ = lg::clampf(scrollTarget_, 0.0f, maxScroll());
        scroll_ = lg::clampf(scroll_, 0.0f, maxScroll());
        if (!animHeightInitialized_ || !open_) {
            animHeight_.snap(targetHeight());
            animHeightInitialized_ = true;
        }
    }

    bool input(const lg::InputEvent &ev) {
        if (!open_) return false;
        if (ev.type == lg::InputEvent::FocusLost || ev.type == lg::InputEvent::Cancel) {
            close();
            return true;
        }
        if (lift_.tracking) {
            if (ev.type == lg::InputEvent::Scroll) return true;
            if (ev.type == lg::InputEvent::KeyDown && ev.keyCode == lg::KeyCode::Escape) {
                resetPress();
                return true;
            }
        }
        // A leave or trackpad contact is not a release. Only another action
        // or cancellation can supersede the primary pointer's capture.
        switch (ev.type) {
        case lg::InputEvent::MouseDown:
        case lg::InputEvent::MiddleMouseDown:
        case lg::InputEvent::ContextMenu:
        case lg::InputEvent::Scroll:
        case lg::InputEvent::KeyDown:
            resetPress();
            break;
        default: break;
        }
        if (menu_.isOpen()) {
            int id = menu_.input(ev);
            if (id > 0) perform(menuRow_, id);
            return true;
        }
        lg::Vec2 point{ev.x, ev.y};
        lg::Rect box = frame();
        bool inside = box.contains(point);
        if (ev.type == lg::InputEvent::MouseMove || ev.type == lg::InputEvent::PointerLeave) {
            trackShine(point);
            clearMotion_.onPointerMove(point, clearRect().contains(point), clearRect());
        } else if (ev.type == lg::InputEvent::MouseUp) {
            trackShine(point);
            clearMotion_.onPointerUp(point, clearRect().contains(point), clearRect());
        }
        switch (ev.type) {
        case lg::InputEvent::MouseMove:
            hovered_ = hit(point);
            if (!pickup_.empty() && (lift_.tracking || (point - dragOrigin_).lenSq() >= kDragThreshold * kDragThreshold)) {
                hovered_ = -1;
                if (!pickupMatches()) {
                    resetPress();
                    return true;
                }
                if (!lift_.tracking) {
                    if (lift_.row != pressed_) lift_ = {};
                    lift_.row = pressed_;
                    lift_.id = entries[pressed_].id;
                    lift_.path = entries[pressed_].path;
                    const auto travel = point - dragOrigin_;
                    lift_.pickup.snap(travel * (-kDragThreshold / std::sqrt(travel.lenSq())));
                    lift_.pickup.setTarget({});
                    lift_.tracking = true;
                    lift_.grab = dragOrigin_ - lift_.offset.value();
                    lift_.amount.target = 1.f;
                    scrollTarget_ = scroll_;
                }
                lift_.offset.snap(point - lift_.grab);
                // Keep the row under the pointer until it leaves the panel,
                // including moves over other rows or the Downloads heading.
                if (!inside) startFileDrag();
            }
            return true;
        case lg::InputEvent::PointerLeave:
            hovered_ = -1;
            return true;
        case lg::InputEvent::ContextMenu: {
            if (!inside) {
                close();
                return true;
            }
            int index = rowAt(point);
            if (valid(index)) {
                menuRow_ = index;
                if (!isSelected(index)) {
                    selectedRows_.clear();
                    selectedRows_.insert(index);
                    selected_ = selectionAnchor_ = index;
                } else {
                    selected_ = index;
                }
                const auto &e = entries[index];
                std::vector<lg::ContextMenu::Item> items;
                if (selectedRows_.size() <= 1) {
                    if (complete(e)) items.push_back({"Open", Open});
#if defined(__APPLE__)
                    items.push_back({"Show in Finder", Reveal});
#else
                    items.push_back({"Show in Folder", Reveal});
#endif
                    if (inProgress(e)) {
                        items.push_back({"Pause", TogglePause});
                        items.push_back({"Stop", Cancel});
                    } else if (e.paused) {
                        items.push_back({"Resume", TogglePause});
                        items.push_back({"Stop", Cancel});
                    } else if (e.canceled && e.retry) {
                        items.push_back({"Retry Download", Retry});
                    }
                    if (e.retry) items.push_back({"Restart", Retry});
                    if (!e.url.empty()) items.push_back({"Copy Address", CopyAddress});
                    if (!inProgress(e)) {
                        items.push_back({"", 0});
                        items.push_back({"Remove From List", Remove});
                    }
                } else {
                    items.push_back({"Remove " + std::to_string(selectedRows_.size()) + " Items From List", RemoveSelected});
                }
                const float menuW = measureContextMenuWidth(menu_, items, lastRenderer_);
                menu_.open(point, std::move(items), viewport_.x, viewport_.y, true, menuW);
            }
            return true;
        }
        case lg::InputEvent::MiddleMouseDown:
            if (!inside) close();
            return true;
        case lg::InputEvent::MiddleMouseUp:
            return true;
        case lg::InputEvent::MouseDown:
            if (!inside) {
                close();
                return true;
            }
            hovered_ = pressed_ = hit(point);
            if (pressed_ == ClearHit) {
                clearShine_ = {};
                clearMotion_.onPointerDown(point);
            }
            if (pressed_ >= PrimaryBase) actionShine_ = {};
            trackShine(point);
            if (pressed_ != ClearHit) {
                const int row = rowAt(point);
                if (valid(row)) {
#if defined(__APPLE__)
                    const bool toggleMod = ev.cmd;
#else
                    const bool toggleMod = ev.ctrl;
#endif
                    if (toggleMod) {
                        if (selectedRows_.count(row)) {
                            selectedRows_.erase(row);
                            selected_ = selectedRows_.empty() ? -1 : *selectedRows_.rbegin();
                        } else {
                            selectedRows_.insert(row);
                            selected_ = selectionAnchor_ = row;
                        }
                    } else if (ev.shift && valid(selectionAnchor_)) {
                        selectedRows_.clear();
                        const int lo = std::min(selectionAnchor_, row);
                        const int hi = std::max(selectionAnchor_, row);
                        for (int r = lo; r <= hi; ++r) selectedRows_.insert(r);
                        selected_ = row;
                    } else if (!isSelected(row) || selectedRows_.size() == 1 || pressed_ != row || !canDrag(entries[row])) {
                        selectedRows_.clear();
                        selectedRows_.insert(row);
                        selected_ = selectionAnchor_ = row;
                    }
                } else {
                    clearSelection();
                }
            }
            if (valid(pressed_) && canDrag(entries[pressed_]) && !ev.shift && !ev.cmd && !ev.ctrl) {
                dragOrigin_ = point;
                for (int i : selectedRows_)
                    if (valid(i) && canDrag(entries[i]))
                        pickup_.push_back({i, entries[i].id, entries[i].path});
            }
            return true;
        case lg::InputEvent::MouseUp: {
            const int target = hit(point);
            const bool click = !lift_.tracking && target == pressed_ && pickupMatches();
            const bool collapse = !pickup_.empty() && selectedRows_.size() > 1;
            resetPress();
            if (click) {
                if (target == ClearHit)
                    clearCompleted();
                else if (target >= RevealBase) {
                    perform(target - RevealBase, Reveal);
                } else if (target >= PrimaryBase) {
                    int rowIdx = target - PrimaryBase;
                    if (valid(rowIdx)) {
                        const auto &ent = entries[rowIdx];
                        if (inProgress(ent) || ent.paused)
                            perform(rowIdx, TogglePause);
                    }
                } else if (valid(target) && ev.clickCount >= 2 && complete(entries[target]))
                    perform(target, Open);
                else if (collapse && valid(target)) {
                    selectedRows_.clear();
                    selectedRows_.insert(target);
                    selected_ = selectionAnchor_ = target;
                }
            }
            return true;
        }
        case lg::InputEvent::Scroll:
            if (inside) {
                scrollTarget_ = lg::clampf(scrollTarget_ - ev.dy, 0.0f, maxScroll());
                hovered_ = -1;
            }
            return true;
        case lg::InputEvent::KeyDown: {
#if defined(__APPLE__)
            const bool mod = ev.cmd;
#else
            const bool mod = ev.ctrl;
#endif
            if (mod && (ev.text == "a" || ev.text == "A" || ev.keyCode == 0)) {
                selectedRows_.clear();
                for (int i = 0; i < static_cast<int>(entries.size()); ++i) selectedRows_.insert(i);
                if (!entries.empty()) {
                    selectionAnchor_ = 0;
                    selected_ = static_cast<int>(entries.size()) - 1;
                }
                return true;
            }
            if (ev.text == " " || ev.keyCode == 49) return keyInput(49, ev.shift);
            return keyInput(ev.keyCode, ev.shift);
        }
        default:
            return false;
        }
    }

    void tick(float dt, bool reducedMotion = false) {
        if (dt <= 0.0f) return;
        // The system panel starts at the tip and grows through full width,
        // with a small overshoot. Preserve velocity on a quick reversal.
        reveal_.target = open_ ? 1.f : 0.f;
        reveal_.response = open_ ? .31f : .32f;
        reveal_.dampingRatio = open_ ? .74f : .89f;
        if (reducedMotion) reveal_.snap(reveal_.target);
        if (lift_.row >= 0 && (!valid(lift_.row) || entries[lift_.row].id != lift_.id ||
                               entries[lift_.row].path != lift_.path)) {
            if (lift_.tracking) resetPress();
            lift_ = {};
        }
        if (lift_.row >= 0) {
            if (lift_.exporting) {
                lift_.transition += dt / .12f;
                if (reducedMotion || lift_.transition >= 1.f) lift_ = {};
            } else if (reducedMotion) {
                if (!lift_.tracking) lift_ = {};
                else {
                    lift_.amount.snap(1.f);
                    lift_.pickup.snap({});
                }
            } else {
                lift_.pickup.step(dt);
                lift_.amount.step(dt);
                lift_.offset.step(dt);
                if (!lift_.tracking && !lift_.amount.moving() && !lift_.offset.x.moving() && !lift_.offset.y.moving())
                    lift_ = {};
            }
        }
        int steps = std::clamp(int(std::ceil(dt * 240)), 1, 12);
        for (int i = 0; i < steps; ++i)
            reveal_.step(dt / steps);
        clearMotion_.step(dt, open_ && std::any_of(entries.begin(), entries.end(), complete));

        // Smooth popover height resize on add/remove/clear.
        const float th = targetHeight();
        if (reducedMotion || !animHeightInitialized_ || !open_) {
            animHeight_.snap(th);
            animHeightInitialized_ = (viewport_.y > 0.f);
        } else {
            animHeight_.target = th;
            for (int i = 0; i < steps; ++i)
                animHeight_.step(dt / steps);
            // At panel-scale coordinates a float can stop changing before
            // the spring's default velocity threshold, keeping frames alive.
            if (std::abs(animHeight_.value - th) < .01f && std::abs(animHeight_.velocity) < .1f)
                animHeight_.snap(th);
        }

        // Smooth scroll easing.
        scrollTarget_ = lg::clampf(scrollTarget_, 0.0f, maxScroll());
        const float scrollEase = 1.0f - std::exp(-dt * 18.0f);
        scroll_ += (scrollTarget_ - scroll_) * scrollEase;
        if (std::abs(scrollTarget_ - scroll_) < 0.05f) scroll_ = scrollTarget_;

        // Smooth hover/press transitions on active button targets.
        const float btnEase = 1.0f - std::exp(-dt * 22.0f);
        if (hovered_ >= PrimaryBase) {
            if (lastHoverId_ != hovered_) { lastHoverId_ = hovered_; hoverLerp_ = 0.f; }
            hoverLerp_ += (1.f - hoverLerp_) * btnEase;
        } else {
            hoverLerp_ *= (1.f - btnEase);
            if (hoverLerp_ < 0.01f) { hoverLerp_ = 0.f; lastHoverId_ = -1; }
        }
        if (pressed_ >= PrimaryBase) {
            if (lastPressId_ != pressed_) { lastPressId_ = pressed_; pressLerp_ = 0.f; }
            pressLerp_ += (1.f - pressLerp_) * btnEase;
        } else {
            pressLerp_ *= (1.f - btnEase);
            if (pressLerp_ < 0.01f) { pressLerp_ = 0.f; lastPressId_ = -1; }
        }

        // Smooth progress and reflow files when rows are inserted or removed.
        const float progEase = 1.0f - std::exp(-dt * 10.0f);
        const float rowEase = 1.0f - std::exp(-dt * 18.0f);
        rowsMoving_ = false;
        for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
            auto &e = entries[i];
            const float target = e.fraction();
            if (e.displayedProgress < 0.f || target < e.displayedProgress - .15f) e.displayedProgress = target;
            else e.displayedProgress += (target - e.displayedProgress) * progEase;
            const float y = kRowHeight * i;
            if (reducedMotion || !open_ || !e.visualY) e.visualY = y;
            else *e.visualY += (y - *e.visualY) * rowEase;
            if (std::abs(y - *e.visualY) < .1f) e.visualY = y;
            else rowsMoving_ = true;
        }

        // Decay removed rows smoothly.
        const float fadeDecay = std::exp(-dt * 16.0f);
        const float heightDecay = std::exp(-dt * 12.0f);
        for (auto it = exiting_.begin(); it != exiting_.end();) {
            it->opacity *= fadeDecay;
            it->height *= heightDecay;
            if (it->opacity < 0.02f) it = exiting_.erase(it);
            else ++it;
        }

        menu_.tick(dt);
    }

    bool isContextMenuOpen() const { return menu_.isOpen(); }
    lg::Rect bounds() const { return frame(); }
    lg::Rect contextMenuBounds() const { return menu_.bounds(); }

    void draw(const lg::ElementContext &ctx, lg::DrawList &parent, lg::Renderer &renderer) {
        lastRenderer_ = &renderer;
        // Reuse the same geometry for hit testing and drawing, including when
        // the window moves to a display with less room beside the anchor.
        rightRoom_ = parent.popupTarget ? std::max(0.f, parent.popupRoom) : 0.f;
        preferredWidth_ = computePreferredWidth(&renderer);
        float progress = lg::clampf(reveal_.value, 0.0f, 1.1f);
        if (std::abs(progress - 1.f) < .001f) progress = 1;
        if (progress <= 0.02f || viewport_.x <= 0.0f || viewport_.y <= 0.0f) return;
        lg::Rect box = frame();
        bool detached = rightRoom_ > 0 && box.right() > viewport_.x - 13;
        lg::DrawList &out = detached ? *parent.popupTarget : parent;
        if (detached) {
            // A closing child panel must not cover the page's drop target.
            if (!open_) out.popupIgnoresMouse = true;
            // A row fits vertically in the existing shadow margin. Extending
            // the frame above the menu bar makes AppKit shift the entire
            // child window down, leaving the pointer and hit testing behind.
            constexpr float shadow = 56.f;
            // Reserve the row's horizontal travel from the first frame.
            // Resizing the window at pickup or release can briefly stretch
            // the previous drawable before the new frame is presented.
            auto area = box.inset(-shadow - box.w, -shadow);
            if (area.y < 0.f) {
                area.h += area.y;
                area.y = 0.f;
            }
            if (menu_.isOpen()) {
                lg::Rect menu = menu_.bounds();
                float x = std::min(area.x, menu.x - 32);
                float y = std::min(area.y, menu.y - 32);
                area = {x, y, std::max(area.right(), menu.right() + 32) - x,
                        std::max(area.bottom(), menu.bottom() + 32) - y};
            }
            out.popupFrame = {std::floor(area.x), std::floor(area.y), std::ceil(area.w), std::ceil(area.h)};
        }
        lg::Vec2 beak{lg::clampf(anchor_.x, box.x + 22.0f, std::max(box.x + 22.0f, box.right() - 22.0f)), anchor_.y};
        // Composite the complete popover before its context menu, including
        // document icons, even when hosted in the detached popup window.
        const lg::DrawList::ScopedOverlayGroup popover(out, lg::DrawList::OverlayLayer::Popover);
        auto xf = drawToolbarPopover(ctx, out, box, beak, progress, glassStyle);
        lg::ThemeColors theme = lg::makeThemeColors(ctx.darkMode);
        lg::Vec4 titleInk = ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .96f) : theme.textPrimary;
        lg::drawPopoverText(ctx, out, xf, "Downloads", box.center().x, box.y + (ctx.darkMode ? 19.5f : 21.f), 13.0f, lg::FontWeight::Regular,
                        titleInk, 1);
        lg::Rect clear = clearRect();
        bool canClear = std::any_of(entries.begin(), entries.end(), complete);
        if (clear.w > 0 && progress > .05f) {
            const bool active = canClear && ctx.windowActive;
            const auto offset = clearMotion_.effectiveOffset(active, true);
            const auto pill = xf.rect(clear);
            GlassButtonState state;
            state.enabled = canClear;
            state.hovered = hovered_ == ClearHit;
            state.pressed = pressed_ == ClearHit;
            // The press owns the highlight even after dragging outside the hit area.
            if (state.pressed) state.shine = clearShine_;
            state.offset = offset * xf.scale;
            const auto before = out.glassOverlay.size();
            drawGlassButtonFace(ctx, out, pill, state, true, {}, {}, xf.opacity);
            // Lift the resting face off the popover. During capture the standard
            // glass tint leaves room for the pointer highlight.
            if (!state.pressed && out.glassOverlay.size() > before)
                out.glassOverlay.back().fillColor.w = ctx.darkMode ? .14f : .72f;
            const auto label = clear.center() + offset;
            lg::Vec4 clearInk = canClear
                ? (ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .90f) : lg::Vec4::rgba(0.f, 0.f, 0.f, .80f))
                : theme.textDisabled;
            lg::drawPopoverText(ctx, out, xf, "Clear", label.x, label.y,
                                12.0f, lg::FontWeight::Medium, clearInk, 1);
        }
        lg::Rect body = bodyRect();
        lg::Rect scaledBody = xf.rect(body);
        lg::Vec4 bodyClip{scaledBody.x, scaledBody.y, scaledBody.w, scaledBody.h};
        if (body.h > 0.0f && body.w > 0.0f) {
            if (entries.empty()) {
                lg::Vec4 emptyInk = ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .76f) : theme.textSecondary;
                lg::drawPopoverText(ctx, out, xf, "No Recent Downloads", box.center().x, body.y + kRowHeight * 0.5f + 1.0f,
                                13.0f, lg::FontWeight::Regular, emptyInk, 1, bodyClip);
            }
            const lg::Vec4 accent = lg::Vec4::hex(ctx.darkMode ? 0x0a84ff : 0x007aff);
            const lg::Vec4 sepColor = ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .16f) : lg::Vec4::rgba(0.f, 0.f, 0.f, .09f);
            const float textX = box.x + kTextX - (ctx.darkMode ? 2.f : 0.f);
            const float nameY = ctx.darkMode ? 19.75f : 20.75f;
            const float detailY = ctx.darkMode ? 35.5f : 36.5f;
            // Render fading removed rows without squishing internal text baselines.
            for (const auto &ex : exiting_) {
                if (ex.opacity <= 0.02f) continue;
                lg::Rect exRow{body.x, body.y + ex.yOffset - scroll_, body.w, kRowHeight};
                if (exRow.bottom() <= body.y || exRow.y >= body.bottom()) continue;
                const float fade = lg::clampf(ex.opacity, 0.f, 1.f);
                lg::PopoverTransform exf = xf;
                exf.opacity *= fade;
                drawEntryIcon(ctx, out, ex.entry, {box.x + 36.f, exRow.y + kButtonCenterY}, exf, bodyClip);
                float textW = std::max(20.f, (exRow.right() - kRevealButtonRightInset - kButtonPointSize * 0.5f - kTextToButtonGap) - textX);
                lg::Vec4 nameCol = ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .96f) : theme.textPrimary;
                lg::Vec4 subCol = ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .78f) : theme.textSecondary;
                lg::drawPopoverText(ctx, out, exf, truncateMiddle(renderer, ex.entry.name, textW, 13.f, lg::FontWeight::Regular),
                                textX, exRow.y + nameY, 13.0f, lg::FontWeight::Regular, nameCol, 0, bodyClip);
                lg::drawPopoverText(ctx, out, exf, truncateTail(renderer, ex.entry.detail, textW, 11.f, lg::FontWeight::Regular),
                                textX, exRow.y + detailY, 11.0f, lg::FontWeight::Regular, subCol, 0, bodyClip);
            }
            auto drawRow = [&](int i, lg::Rect row, lg::PopoverTransform xf, lg::Vec4 bodyClip, float lift) {
                const auto &entry = entries[i];
                const float textX = row.x + kTextX - (ctx.darkMode ? 2.f : 0.f);
                bool selected = isSelected(i);
                bool active = inProgress(entry);
                bool showPrimary = hasPrimaryButton(entry);
                if (selected) {
                    const auto selection = xf.rect(row.inset(kSelectionInsetX, 0.f));
                    out.uiOverlayRects.push_back(lg::makeRectCmd(ctx, selection, kSelectionRadius * xf.scale,
                        xf.fade(accent), {}, 0, xf.fade(lg::Vec4::hex(0, .23f * lift)), 12.f * lift, 4.f * lift, bodyClip));
                }
                if (i > 0 && !isSelected(i - 1) && !isSelected(i)) {
                    float sepX = box.x + kSeparatorX;
                    float sepW = std::max(0.0f, box.w - kSeparatorX - kSeparatorRightInset);
                    lg::drawPopoverRect(ctx, out, xf, {sepX, row.y + 0.1f, sepW, 1.0f}, 0, sepColor, bodyClip);
                }
                drawEntryIcon(ctx, out, entry, {row.x + 36.f, row.y + kButtonCenterY}, xf, bodyClip);
                lg::Rect primaryBtn = primaryButtonRect(i, row);
                lg::Rect revealBtn = revealButtonRect(i, row);
                float primaryX = primaryBtn.center().x;
                float revealX = revealBtn.center().x;
                float rightLimit = (showPrimary ? primaryX : revealX) - kButtonPointSize * 0.5f - kTextToButtonGap;
                if (rightLimit > textX) {
                    float textW = rightLimit - textX;
                    lg::Rect labelBounds = xf.rect({textX, bodyClip.w > 0 ? body.y : row.y, textW, bodyClip.w > 0 ? body.h : row.h});
                    lg::Vec4 labelClip{labelBounds.x, labelBounds.y, labelBounds.w, labelBounds.h};
                    lg::Vec4 nameColor = selected ? lg::Vec4::hex(0xffffff)
                        : (ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .96f) : theme.textPrimary);
                    lg::Vec4 statusColor = selected ? lg::Vec4::rgba(1.f, 1.f, 1.f, .92f)
                        : (ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .78f) : theme.textSecondary);
                    std::string subText = hoverStatusForRow(i);
                    if (subText.empty()) {
                        subText = entry.detail;
                        if (entry.canceled && subText.empty()) subText = "Stopped";
                        else if (entry.paused && subText.empty()) subText = "Paused";
                        if (active && entry.bytesPerSecond >= 1) {
                            auto fits = [&](const std::string& text) {
                                return renderer.measureTextWidth(text, 11.f, lg::FontWeight::Regular) <= textW;
                            };
                            if (!fits(subText))
                                subText = compactDownloadProgress(entry.receivedBytes, entry.totalBytes, entry.bytesPerSecond, fits);
                        }
                    }
                    std::string displayName = truncateMiddle(renderer, entry.name, textW, 13.0f, lg::FontWeight::Regular);
                    std::string displaySub = truncateTail(renderer, subText, textW, 11.0f, lg::FontWeight::Regular);
                    if (active) {
                        lg::drawPopoverText(ctx, out, xf, displayName, textX, row.y + 13.5f, 13.0f,
                                        lg::FontWeight::Regular, nameColor, 0, labelClip);
                        float barRight = primaryX - kButtonPointSize * 0.5f - 9.0f;
                        float barW = std::max(40.0f, barRight - textX);
                        lg::Rect bar{textX, row.y + kProgressBarCenter - kBarHeight * 0.5f, barW, kBarHeight};
                        lg::Vec4 trackFill = selected ? lg::Vec4::rgba(0.f, 0.f, 0.f, .09f)
                            : (ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .22f) : lg::Vec4::rgba(0.f, 0.f, 0.f, .085f));
                        lg::Vec4 trackRim = selected ? lg::Vec4::rgba(0.f, 0.f, 0.f, .05f)
                            : (ctx.darkMode ? lg::Vec4::rgba(1.f, 1.f, 1.f, .06f) : lg::Vec4::rgba(0.f, 0.f, 0.f, .05f));
                        out.uiOverlayRects.push_back(
                            lg::makeRectCmd(ctx, xf.rect(bar), bar.h * 0.5f * xf.scale, xf.fade(trackFill),
                                        xf.fade(trackRim), 0.5f * xf.scale, {}, 0.f, 0.f, bodyClip));
                        const float frac = entry.displayedProgress >= 0.f ? entry.displayedProgress : entry.fraction();
                        lg::Rect inner = bar.inset(0.5f, 0.5f);
                        float fillW = std::max(inner.h, inner.w * frac);
                        lg::drawPopoverRect(ctx, out, xf, {inner.x, inner.y, fillW, inner.h}, inner.h * 0.5f,
                                        selected ? lg::Vec4::hex(0xffffff) : accent, bodyClip);
                        lg::drawPopoverText(ctx, out, xf, displaySub, textX, row.y + 41.0f, 11.0f,
                                        lg::FontWeight::Regular, statusColor, 0, labelClip);
                    } else {
                        lg::drawPopoverText(ctx, out, xf, displayName, textX, row.y + nameY, 13.0f,
                                        lg::FontWeight::Regular, nameColor, 0, labelClip);
                        lg::drawPopoverText(ctx, out, xf, displaySub, textX, row.y + detailY, 11.0f,
                                        lg::FontWeight::Regular, statusColor, 0, labelClip);
                    }
                }
                const float selT = selected ? 1.f : 0.f;
                if (showPrimary) {
                    const char *primarySymbol = active ? "sf:pause.fill" : "sf:play.fill";
                    bool resumeStyle = entry.paused;
                    float hov = (lastHoverId_ == PrimaryBase + i) ? hoverLerp_ : 0.f;
                    float prs = (lastPressId_ == PrimaryBase + i) ? pressLerp_ : 0.f;
                    drawCircleAction(ctx, out, primaryBtn.center(), primarySymbol, resumeStyle, selT, hov, prs, accent, xf, bodyClip);
                }
                {
                    float hov = (lastHoverId_ == RevealBase + i) ? hoverLerp_ : 0.f;
                    float prs = (lastPressId_ == RevealBase + i) ? pressLerp_ : 0.f;
                    drawCircleAction(ctx, out, revealBtn.center(), "sf:magnifyingglass", false, selT, hov, prs, accent, xf, bodyClip);
                }
            };
            for (int i = 0; i < int(entries.size()); ++i) {
                const auto row = rowRect(i);
                if (row.bottom() <= body.y || row.y >= body.bottom()) continue;
                if (lift_.row != i) drawRow(i, row, xf, bodyClip, 0.f);
            }
            if (valid(lift_.row)) {
                // Draw the same row, with its own overlay group so other rows'
                // text and icons cannot bleed through it during the lift.
                const lg::DrawList::ScopedOverlayGroup lifted(out, lg::DrawList::OverlayLayer::Popover);
                const auto delta = lift_.offset.value() + lift_.pickup.value();
                auto row = rowRect(lift_.row);
                row.x += delta.x;
                row.y += delta.y;
                const float amount = lg::clampf(lift_.amount.value, 0.f, 1.f);
                const float t = lift_.transition;
                const float fade = (1.f - t) * (1.f - t);
                const float scale = (ctx.reducedMotion ? 1.f : 1.f + .035f * amount) * (.15f + .85f * fade);
                const auto anchor = lift_.grab + delta;
                lg::PopoverTransform pose{anchor, scale, fade};
                if (!lift_.exporting) {
                    const auto shift = xf.pt(anchor.x, anchor.y) - anchor;
                    pose.scale *= xf.scale;
                    row.x += shift.x / pose.scale;
                    row.y += shift.y / pose.scale;
                    pose.opacity *= xf.opacity;
                }
                drawRow(lift_.row, row, pose, {}, amount);
            }
        }
        if (menu_.isOpen()) menu_.draw(contextMenuAppearance(ctx), out, &renderer);
        if (detached)
            for (auto &text : out.texts)
                text.toolbarCoverage = true;
    }

  private:
    enum Action { Reveal = 1, TogglePause, Remove, RemoveSelected, Open, Cancel, Retry, CopyAddress };
    static constexpr int ClearHit = -2;
    static constexpr int PrimaryBase = 1000000;
    static constexpr int RevealBase = 2000000;
    static constexpr float kHeaderHeight = 46.0f;
    static constexpr float kRowHeight = 52.0f;
    static constexpr float kBottomPadding = 12.0f;
    static constexpr float kSelectionInsetX = 10.0f;
    static constexpr float kSelectionRadius = 13.0f;
    static constexpr float kDragThreshold = 5.0f;
    static constexpr float kTextX = 60.5f;
    static constexpr float kSeparatorX = 60.5f;
    static constexpr float kSeparatorRightInset = 17.0f;
    static constexpr float kPrimaryButtonRightInset = 49.0f;
    static constexpr float kRevealButtonRightInset = 26.0f;
    static constexpr float kButtonCenterY = 26.0f;
    static constexpr float kButtonPointSize = 14.5f;
    static constexpr float kButtonHitSize = 20.0f;
    static constexpr float kTextToButtonGap = 10.0f;
    static constexpr float kBarHeight = 6.0f;
    static constexpr float kProgressBarCenter = 27.75f;
    struct ExitingRow {
        Entry entry;
        float yOffset = 0.0f;
        float height = kRowHeight;
        float opacity = 1.0f;
    };
    bool open_ = false;
    bool animHeightInitialized_ = false;
    lg::GlassShineAnchor clearShine_, actionShine_;
    lg::GlassInteractionState clearMotion_;
    lg::Spring1D reveal_{0.0f, 0.27f, 0.56f};
    lg::Spring1D animHeight_{kHeaderHeight + kBottomPadding + kRowHeight, .24f, .86f};
    lg::Vec2 anchor_, viewport_;
    lg::Vec2 dragOrigin_;
    struct RowLift {
        int row = -1;
        uint32_t id = 0;
        std::string path;
        bool tracking = false, exporting = false;
        lg::Spring2D pickup{{}, .15f, .9f};
        lg::Vec2 grab{};
        lg::Spring2D offset{{}, .24f, .86f};
        lg::Spring1D amount{0.f, .22f, .85f};
        float transition = 0.f;
    } lift_;
    struct PickupFile {
        int row;
        uint32_t id;
        std::string path;
    };
    std::vector<PickupFile> pickup_;
    void resetPress() {
        if (lift_.tracking) {
            lift_.tracking = false;
            lift_.offset.snap(lift_.offset.value() + lift_.pickup.value());
            lift_.pickup.snap({});
            lift_.amount.target = 0.f;
            lift_.offset.setTarget({});
        }
        pressed_ = -1;
        pickup_.clear();
    }
    bool pickupMatches() const {
        return std::all_of(pickup_.begin(), pickup_.end(), [&](const auto& file) {
            if (!valid(file.row)) return false;
            const auto& entry = entries[file.row];
            return canDrag(entry) && entry.id == file.id && entry.path == file.path;
        });
    }
    void startFileDrag() {
        if (!onDragFiles || !valid(pressed_)) {
            resetPress();
            return;
        }
        const auto& icon = entryIcon(entries[pressed_]);
        std::vector<std::string> paths;
        std::set<std::string> seen;
        for (const auto& file : pickup_)
            if (seen.insert(file.path).second) paths.push_back(file.path);
        // AppKit can deliver the release synchronously, or consume it entirely.
        resetPress();
        if (onDragFiles(paths, icon)) {
            lift_.exporting = true;
            close();
        }
    }
    float preferredWidth_ = 292.f;
    int selected_ = -1, selectionAnchor_ = -1, hovered_ = -1, pressed_ = -1, menuRow_ = -1;
    std::set<int> selectedRows_;
    bool isSelected(int index) const { return selectedRows_.count(index) > 0; }
    void clearSelection() { selectedRows_.clear(); selected_ = selectionAnchor_ = -1; }
    int lastHoverId_ = -1, lastPressId_ = -1;
    float hoverLerp_ = 0.0f, pressLerp_ = 0.0f;
    float scroll_ = 0.0f, scrollTarget_ = 0.0f, rightRoom_ = 0;
    std::vector<ExitingRow> exiting_;
    bool rowsMoving_ = false;
    lg::ContextMenu menu_;
    lg::Renderer* lastRenderer_ = nullptr;

    float computePreferredWidth(lg::Renderer* renderer) const {
        if (entries.empty() && exiting_.empty()) return 292.f;
        float needed = 320.f;
        auto measure = [&](const std::string& text, float size) -> float {
            if (text.empty()) return 0.f;
            return renderer ? renderer->measureTextWidth(text, size, lg::FontWeight::Regular)
                            : float(text.size()) * (size * 0.56f);
        };
        for (const auto& entry : entries) {
            const bool hasPrimary = (inProgress(entry) && bool(entry.setPaused)) ||
                                    (entry.paused && (bool(entry.setPaused) || bool(entry.onResumeAttempt))) ||
                                    (entry.canceled && bool(entry.retry));
            const float rightInset = (hasPrimary ? kPrimaryButtonRightInset : kRevealButtonRightInset) +
                                     kButtonHitSize * 0.5f + kTextToButtonGap + 6.f;
            const float nameW = std::min(220.f, measure(entry.name, 13.f));
            // Keep controls stationary as the rate and estimate change.
            const float detailW = inProgress(entry) ? 250.f : std::min(250.f, measure(entry.detail, 11.f));
            needed = std::max(needed, std::ceil(kTextX + std::max(nameW, detailW) + rightInset));
        }
        return lg::clampf(needed, 320.f, 396.f);
    }

    enum class Document { Generic, Archive, Extension };

    // Cache the folded paper and its badge at 4x. All platforms use the
    // same artwork without looking up a file that may still be downloading.
    static lg::Image documentIcon(Document kind) {
        constexpr int w = 21 * 4, h = 27 * 4;
        std::vector<uint8_t> pixels(w * h * 4);
        for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) {
            const float x = (i + .5f) / 4 - 10.5f, y = (j + .5f) / 4 - 13.5f;
            const float ax = std::abs(x);
            if (x - y > 16 || std::hypot(std::max(0.f, ax - 9), std::max(0.f, std::abs(y) - 12)) > 1.5f)
                continue;
            const bool fold = x > 2.5f && y < -5.5f;
            int paper = fold ? 255 : int(245 - std::max(0.f, x - y) * 1.4f);
            if (kind == Document::Archive) {
                if (ax < 1.5f && y > -12.5f && y < -6.f)
                    paper = ax < .65f && y > -11.f && y < -7.f ? 235 : 180;
                if (y > -5.f && y < 1.f && ax < 1.65f && (int(y + 5) % 2 == (x > 0)))
                    paper = 177;
            } else if (kind == Document::Generic) {
                if (ax < 6 && y > -4 && y < 7.5f) paper = ax > 5.5f || y > 6.f ? 202 : 229;
                if ((ax < 1 && y > -3.5f && y < 0) || (y >= 0 && ax + y < 3)) paper = 175;
            }
            unsigned rgb = paper * 0x010101u;
            if (kind == Document::Extension && x*x + y*y < 64.f) {
                const float r = x*x + y*y;
                if (r < 3.3f * 3.3f) rgb = 0x1a73e8;
                else if (r < 16.f) rgb = 0xffffff;
                else if (y < -4 || (x < 0 && y < 2 && y < x * 1.732f + 8)) rgb = 0xde392e;
                else rgb = x > 0 && (y < 2 || y > 8 - 1.732f * x) ? 0xfbbf0d : 0x299b48;
            }
            auto* p = pixels.data() + 4 * (j * w + i);
            p[0] = uint8_t(rgb >> 16); p[1] = uint8_t(rgb >> 8); p[2] = uint8_t(rgb); p[3] = 255;
        }
        return lg::Image::fromPixels(w, h, pixels, lg::PixelFormat::PremultipliedRGBA8);
    }

    static const lg::Image& entryIcon(const Entry& entry) {
        static const lg::Image generic = documentIcon(Document::Generic);
        static const lg::Image archive = documentIcon(Document::Archive);
        static const lg::Image extension = documentIcon(Document::Extension);
        auto suffix = entry.name.substr(entry.name.size() > 4 ? entry.name.size() - 4 : 0);
        for (char& ch : suffix) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return suffix == ".zip" ? archive : suffix == ".crx" ? extension : generic;
    }

    static void drawEntryIcon(const lg::ElementContext& ctx, lg::DrawList& out, const Entry& entry, lg::Vec2 center,
                              const lg::PopoverTransform& xf, lg::Vec4 clip) {
        if (entry.symbol != "lg:file.sheet") {
            lg::drawPopoverText(ctx, out, xf, entry.symbol, center.x, center.y, 26, lg::FontWeight::Regular,
                            lg::Vec4::hex(0x2866c4), 1, clip);
        } else if (!ctx.darkMode) {
            drawFileIcon(ctx, out, center, xf, clip);
        } else {
            lg::ImageStyle style;
            style.layer = lg::ImageLayer::Overlay;
            style.clipRect = clip;
            style.opacity = xf.opacity;
            out.drawImage(entryIcon(entry),
                          xf.rect({center.x - 10.5f, center.y - 13.5f, 21.f, 27.f}), style);
        }
    }

    static std::vector<size_t> utf8Offsets(const std::string &s) {
        std::vector<size_t> off;
        for (size_t i = 0; i < s.size();) {
            off.push_back(i);
            unsigned char c = static_cast<unsigned char>(s[i]);
            i += (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
            if (i > s.size()) i = s.size();
        }
        off.push_back(s.size());
        return off;
    }
    static std::string truncateTail(lg::Renderer &r, const std::string &s, float maxW, float size, lg::FontWeight w) {
        if (s.empty() || maxW <= 0.f || r.measureTextWidth(s, size, w) <= maxW) return s;
        const std::string ell = "\xe2\x80\xa6";
        auto off = utf8Offsets(s);
        size_t lo = 0, hi = off.size() - 1;
        while (lo + 1 < hi) {
            size_t mid = (lo + hi) / 2;
            if (r.measureTextWidth(s.substr(0, off[mid]) + ell, size, w) <= maxW) lo = mid;
            else hi = mid;
        }
        return lo == 0 ? ell : (s.substr(0, off[lo]) + ell);
    }
    static std::string truncateMiddle(lg::Renderer &r, const std::string &s, float maxW, float size, lg::FontWeight w) {
        if (s.empty() || maxW <= 0.f || r.measureTextWidth(s, size, w) <= maxW) return s;
        const std::string ell = "\xe2\x80\xa6";
        auto off = utf8Offsets(s);
        const size_t n = off.size() - 1;
        if (n <= 2) return truncateTail(r, s, maxW, size, w);
        size_t lo = 0, hi = n - 1;
        while (lo + 1 < hi) {
            size_t mid = (lo + hi) / 2;
            size_t head = (mid + 1) / 2;
            size_t tail = mid - head;
            std::string cand = s.substr(0, off[head]) + ell + s.substr(off[n - tail]);
            if (r.measureTextWidth(cand, size, w) <= maxW) lo = mid;
            else hi = mid;
        }
        if (lo == 0) return ell;
        size_t head = (lo + 1) / 2;
        size_t tail = lo - head;
        return s.substr(0, off[head]) + ell + s.substr(off[n - tail]);
    }
    static bool complete(const Entry &entry) { return !entry.canceled && entry.progress >= 1.0f; }
    static bool canDrag(const Entry& entry) {
        return complete(entry) && !entry.paused && !entry.path.empty();
    }
    static bool inProgress(const Entry &entry) { return !complete(entry) && !entry.paused && !entry.canceled; }
    static bool hasPrimaryButton(const Entry &entry) {
        return inProgress(entry) || entry.paused;
    }
    static void drawCircleAction(const lg::ElementContext &ctx, lg::DrawList &out, lg::Vec2 center, const char *symbol,
                                 bool resumeStyle, float selT, float hovered, float pressed, lg::Vec4 accent,
                                 const lg::PopoverTransform &xf, lg::Vec4 clip) {
        selT = lg::clampf(selT, 0.f, 1.f);
        hovered = lg::clampf(hovered, 0.f, 1.f);
        pressed = lg::clampf(pressed, 0.f, 1.f);
        auto lc = [](lg::Vec4 a, lg::Vec4 b, float t) -> lg::Vec4 {
            return {lg::lerpf(a.x, b.x, t), lg::lerpf(a.y, b.y, t), lg::lerpf(a.z, b.z, t), lg::lerpf(a.w, b.w, t)};
        };
        lg::Vec4 unselDisc;
        if (resumeStyle) {
            const lg::Vec4 base = lg::Vec4::hex(0xff9500);
            const lg::Vec4 dark = lg::Vec4::hex(0xbf7000);
            unselDisc = lc(base, dark, pressed);
        } else if (ctx.darkMode) {
            const float a = lg::lerpf(lg::lerpf(0.60f, 0.80f, hovered), 0.90f, pressed);
            unselDisc = lg::Vec4::rgba(1.f, 1.f, 1.f, a);
        } else {
            const float a = lg::lerpf(lg::lerpf(0.36f, 0.62f, hovered), 0.75f, pressed);
            unselDisc = lg::Vec4::rgba(0.f, 0.f, 0.f, a);
        }
        lg::Vec4 selDisc = lg::Vec4::rgba(1.f, 1.f, 1.f, lg::lerpf(1.0f, 0.70f, pressed));
        lg::Vec4 disc = lc(unselDisc, selDisc, selT);
        lg::drawPopoverRect(ctx, out, xf,
                        {center.x - kButtonPointSize * 0.5f, center.y - kButtonPointSize * 0.5f, kButtonPointSize,
                         kButtonPointSize},
                        kButtonPointSize * 0.5f, disc, clip);
        lg::Vec4 unselGlyph = ctx.darkMode ? lg::Vec4::hex(0x4c4d52) : lg::Vec4::rgba(1.f, 1.f, 1.f, .96f);
        lg::drawPopoverText(ctx, out, xf, symbol, center.x, center.y, 7.6f, lg::FontWeight::Bold,
                        lc(unselGlyph, accent, selT), 1, clip);
    }
    std::string hoverStatusForRow(int index) const {
        if (!valid(index)) return {};
        const auto &e = entries[index];
        if (hovered_ == PrimaryBase + index && hasPrimaryButton(e)) {
            if (inProgress(e)) return "Pause";
            if (e.paused) return "Resume";
        }
        if (hovered_ == RevealBase + index) {
#if defined(__APPLE__)
            return "Show in Finder";
#else
            return "Show in Folder";
#endif
        }
        return {};
    }
    bool valid(int index) const { return index >= 0 && index < static_cast<int>(entries.size()); }
    float targetHeight() const {
        float y = lg::clampf(anchor_.y + 11.0f, 0.0f, viewport_.y);
        return std::min(kHeaderHeight + kBottomPadding + kRowHeight * std::max<size_t>(1, entries.size()),
                        std::max(0.0f, viewport_.y - y - 8.0f));
    }
    lg::Rect frame() const {
        float width = std::min(preferredWidth_, std::max(0.0f, viewport_.x - 12.0f));
        float y = lg::clampf(anchor_.y + 11.0f, 0.0f, viewport_.y);
        float maxH = std::max(0.0f, viewport_.y - y - 8.0f);
        float height = animHeightInitialized_ ? lg::clampf(animHeight_.value, kHeaderHeight + kBottomPadding, maxH)
                                              : targetHeight();
        float right = lg::clampf(anchor_.x + width * 0.5f, width, std::max(width, viewport_.x + rightRoom_ - 13.0f));
        return {right - width, y, width, height};
    }
    lg::Rect clearRect() const {
        lg::Rect box = frame();
        if (box.w < 130 || box.h < 35) return {};
        constexpr float kClearW = 52.0f;
        return {box.right() - kClearW - 10.0f, box.y + 11.0f, kClearW, 24.0f};
    }
    lg::Rect bodyRect() const {
        lg::Rect box = frame();
        return {box.x, box.y + kHeaderHeight, box.w, std::max(0.0f, box.h - kHeaderHeight - kBottomPadding)};
    }
    float rowOffset(int index) const {
        return valid(index) ? entries[index].visualY.value_or(kRowHeight * index) : kRowHeight * index;
    }
    lg::Rect rowRect(int index) const {
        lg::Rect body = bodyRect();
        return {body.x, body.y + rowOffset(index) - scroll_, body.w, kRowHeight};
    }
    lg::Rect primaryButtonRect(int index) const { return primaryButtonRect(index, rowRect(index)); }
    lg::Rect primaryButtonRect(int, lg::Rect row) const {
        float cx = row.right() - kPrimaryButtonRightInset;
        return {cx - kButtonHitSize * 0.5f, row.y + kButtonCenterY - kButtonHitSize * 0.5f, kButtonHitSize,
                kButtonHitSize};
    }
    lg::Rect revealButtonRect(int index) const { return revealButtonRect(index, rowRect(index)); }
    lg::Rect revealButtonRect(int, lg::Rect row) const {
        float cx = row.right() - kRevealButtonRightInset;
        return {cx - kButtonHitSize * 0.5f, row.y + kButtonCenterY - kButtonHitSize * 0.5f, kButtonHitSize,
                kButtonHitSize};
    }
    float maxScroll() const { return std::max(0.0f, kRowHeight * entries.size() - bodyRect().h); }
    int rowAt(lg::Vec2 p) const {
        lg::Rect body = bodyRect();
        if (!body.contains(p)) return -1;
        // During reflow the last drawn row owns any overlapping area.
        const float y = p.y - body.y + scroll_;
        for (int i = int(entries.size()) - 1; i >= 0; --i) {
            const float top = rowOffset(i);
            if (y >= top && y < top + kRowHeight) return i;
        }
        return -1;
    }
    void trackShine(lg::Vec2 point) {
        if (pressed_ == ClearHit) {
            clearShine_.update(clearRect(), point);
        } else if (pressed_ >= PrimaryBase) {
            // The hit target has extra padding. Stop the light at the visible disk.
            const auto hit = pressed_ >= RevealBase ? revealButtonRect(pressed_ - RevealBase)
                                                    : primaryButtonRect(pressed_ - PrimaryBase);
            actionShine_.update(hit.inset((kButtonHitSize - kButtonPointSize) * .5f), point);
        }
    }
    int hit(lg::Vec2 point) const {
        lg::Rect clear = clearRect();
        if (clear.w > 0 && clear.contains(point) &&
            std::any_of(entries.begin(), entries.end(), complete))
            return ClearHit;
        int index = rowAt(point);
        if (valid(index)) {
            if (revealButtonRect(index).contains(point)) return RevealBase + index;
            if (hasPrimaryButton(entries[index]) && primaryButtonRect(index).contains(point))
                return PrimaryBase + index;
        }
        return index;
    }
    void notify(int index, const std::string &action) {
        if (onAction) onAction(index, action);
    }
    void perform(int index, int action) {
        if (!valid(index)) return;
        switch (action) {
        case Reveal:
            notify(index, "reveal");
            break;
        case Open:
            notify(index, "open");
            break;
        case CopyAddress:
            notify(index, "copy_address");
            break;
        case TogglePause:
            if (!complete(entries[index]) && !entries[index].canceled) {
                auto &ent = entries[index];
                const bool wantPause = !ent.paused;
                if (!wantPause && ent.onResumeAttempt) ent.onResumeAttempt();
                if (ent.setPaused) {
                    ent.setPaused(wantPause);
                    ent.paused = wantPause;
                    if (wantPause) {
                        auto pos = ent.detail.find(" — ");
                        if (pos != std::string::npos) ent.detail = ent.detail.substr(0, pos);
                        auto paren = ent.detail.find(" (");
                        if (paren != std::string::npos) ent.detail = ent.detail.substr(0, paren);
                        if (ent.detail.empty()) ent.detail = "Paused";
                        else ent.detail += " — paused";
                    } else {
                        auto pos = ent.detail.find(" — paused");
                        if (pos != std::string::npos) ent.detail = ent.detail.substr(0, pos) + " — resuming…";
                    }
                } else if (!wantPause && ent.retry) {
                    auto retryFn = ent.retry;
                    retryFn();
                }
            }
            break;
        case Retry:
            // A blocked or abandoned restart leaves the existing file intact.
            if (auto retry = entries[index].retry) retry();
            break;
        case Cancel:
            if (!complete(entries[index]) && !entries[index].canceled) {
                auto cancelFn = entries[index].cancel;
                entries[index].canceled = true;
                entries[index].paused = false;
                if (cancelFn) cancelFn();
            }
            break;
        case RemoveSelected: {
            removeSelected();
            break;
        }
        case Remove: {
            if (!complete(entries[index]) && !entries[index].canceled && entries[index].cancel) {
                auto cancelFn = entries[index].cancel;
                cancelFn();
            }
            notify(index, "remove");
            eraseRow(index);
            clearSelection();
            break;
        }
        }
        scrollTarget_ = lg::clampf(scrollTarget_, 0.0f, maxScroll());
        scroll_ = lg::clampf(scroll_, 0.0f, maxScroll());
        if (!animHeightInitialized_ || !open_) {
            animHeight_.snap(targetHeight());
            animHeightInitialized_ = true;
        }
    }
    void removeSelected() {
        if (selectedRows_.empty()) {
            if (valid(selected_)) perform(selected_, Remove);
            return;
        }
        std::vector<int> indices(selectedRows_.rbegin(), selectedRows_.rend());
        clearSelection();
        for (int idx : indices) {
            if (valid(idx)) perform(idx, Remove);
        }
    }
    void clearCompleted() {
        for (int i = static_cast<int>(entries.size()) - 1; i >= 0; --i) {
            if (complete(entries[i])) perform(i, Remove);
        }
        clearSelection();
        hovered_ = -1;
        scrollTarget_ = lg::clampf(scrollTarget_, 0.0f, maxScroll());
        scroll_ = lg::clampf(scroll_, 0.0f, maxScroll());
        if (!animHeightInitialized_ || !open_) {
            animHeight_.snap(targetHeight());
            animHeightInitialized_ = true;
        }
    }
    void select(int index, bool extend = false) {
        if (!valid(index)) return;
        if (extend && valid(selectionAnchor_)) {
            selectedRows_.clear();
            const int lo = std::min(selectionAnchor_, index);
            const int hi = std::max(selectionAnchor_, index);
            for (int r = lo; r <= hi; ++r) selectedRows_.insert(r);
            selected_ = index;
        } else {
            selectedRows_.clear();
            selectedRows_.insert(index);
            selected_ = selectionAnchor_ = index;
        }
        float top = kRowHeight * index;
        if (top < scrollTarget_)
            scrollTarget_ = top;
        else if (top + kRowHeight > scrollTarget_ + bodyRect().h)
            scrollTarget_ = top + kRowHeight - bodyRect().h;
        scrollTarget_ = lg::clampf(scrollTarget_, 0.0f, maxScroll());
    }
    bool keyInput(uint32_t code, bool shift = false) {
        int count = static_cast<int>(entries.size());
        switch (code) {
        case lg::KeyCode::Escape:
            close();
            return true;
        case lg::KeyCode::DownArrow:
            if (count > 0) select(std::min(count - 1, selected_ + 1), shift);
            return true;
        case lg::KeyCode::UpArrow:
            if (count > 0) select(selected_ < 0 ? count - 1 : std::max(0, selected_ - 1), shift);
            return true;
        case lg::KeyCode::Home:
            select(0, shift);
            return true;
        case lg::KeyCode::End:
            select(count - 1, shift);
            return true;
        case lg::KeyCode::Return:
        case lg::KeyCode::KeypadEnter:
            if (valid(selected_)) {
                const auto &ent = entries[selected_];
                if (complete(ent)) perform(selected_, Open);
                else if (ent.canceled) perform(selected_, Retry);
                else perform(selected_, TogglePause);
            }
            return true;
        case 49: // Space
            if (valid(selected_)) {
                const auto &ent = entries[selected_];
                if (complete(ent)) perform(selected_, Open);
                else if (ent.canceled) perform(selected_, Retry);
                else perform(selected_, TogglePause);
            }
            return true;
        case lg::KeyCode::Backspace:
        case lg::KeyCode::ForwardDelete:
            removeSelected();
            return true;
        default:
            return true;
        }
    }
};

} // namespace safarium
