#pragma once

#include "browser_toolbar.hpp"
#include <optional>

namespace safarium {

class SeparateStrip {
public:
    static constexpr float kHeight = 38.0f;
    static constexpr float kTrackHeight = 32.0f;
    static constexpr float kHorizontalInset = 7.5f;

    bool refractiveGlass = true;
    bool hdrDisabled = false;
    std::optional<lg::Vec4> toolbarColor;
    std::function<void(int, lg::Rect, bool)> onHoverChanged;

    void layout(lg::Rect bounds, BrowserToolbar& toolbar);
    void tick(float dt);
    bool input(const lg::InputEvent&, BrowserToolbar&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, BrowserToolbar&);
    lg::Rect tabRect(int index) const;
    int tabAt(lg::Vec2 point) const;
    bool dragging() const { return dragging_; }
    bool detached() const { return dragging_ && drag_.outside; }
    int draggedTab() const { return dragging_ ? pressed_ : -1; }
    lg::Vec2 dragPointer() const { return pointer_; }
    bool capturesPointer() const { return captured_; }
    bool isSettling() const {
        return visible() && (slots_ != targets_ || reorderLift_.settling() || !dropOrigins_.empty() ||
                             (switchDeparting_ >= 0 && switchElapsed_ < kSwitchDuration));
    }
    bool visible() const { return bounds_.w > 0 && bounds_.h > 0; }
    void setExternalDrop(int insertionIndex);
    void clearExternalDrop();
    int externalDropIndex() const { return externalDropIndex_; }
    lg::Rect externalDropSlotRect() const;
    std::vector<lg::Rect> currentSlots() const { return slots_; }
    void finishReflow() { dropOrigins_.clear(); slots_ = targets_; velocities_.assign(slots_.size(), 0.f); }
    void beginDropReflow(std::vector<lg::Rect> fromSlots, int insertedIndex = -1, lg::Rect incomingStart = {});

private:
    GlassDragLift reorderLift_;
    bool reduced_ = false;
    lg::Rect bounds_, track_;
    std::vector<lg::Rect> slots_, targets_, dropOrigins_;
    std::vector<float> velocities_;
    float dropElapsed_ = 0, dropDuration_ = 0;
    lg::TabDrag drag_;
    std::vector<int> order_;
    lg::Vec2 pointer_{-100, -100}, pressOrigin_;
    lg::Rect dragOrigin_;
    int pressed_ = -1, hovered_ = -1, closePressed_ = -1;
    int externalDropIndex_ = -1;
    int audioPressed_ = -1;
    lg::Rect externalDropSlot_{};
    bool captured_ = false, dragging_ = false;
    bool shift_ = false, command_ = false;
    float hoverOpacity_ = 0;
    int switchLastSelected_ = -1;
    int switchDeparting_ = -1;
    lg::Rect switchPillFrom_{};
    float switchElapsed_ = 0.25f;
    static constexpr float kSwitchDuration = 0.25f;
    lg::Rect currentSelectionPill(int selected) const;

    lg::Rect closeRect(int index) const;
    void updateHover(int index);
    void cancelDrag(int landing = -1);
    void retarget();
    void updateDrag(BrowserToolbar&);
    void drawSlot(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, BrowserToolbar&, int index, bool raised, lg::Rect floating = {});
};

} // namespace safarium
