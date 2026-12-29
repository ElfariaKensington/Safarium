#pragma once

#include "browser_toolbar.hpp"

namespace safarium {

class VerticalRail {
public:
    static constexpr float width = 52.0f;
    static constexpr float rowSize = 32.0f;
    static constexpr float rowSpacing = 4.0f;

    void layout(lg::Rect, BrowserToolbar&);
    void tick(float dt);
    bool input(const lg::InputEvent&, BrowserToolbar&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, BrowserToolbar&);
    lg::Rect tabRect(int index) const;
    int hit(lg::Vec2) const;
    bool dragging() const { return dragging_; }
    bool detached() const { return dragging_ && detached_; }
    int draggedTab() const { return dragging_ ? pressed_ : -1; }
    lg::Vec2 dragPointer() const { return pointer_; }
    bool capturesPointer() const { return capture_ != Capture::none; }
    void dismissPreview();
    void setPreviewEnabled(bool enabled);
    void setExternalDrop(int insertionIndex);
    void clearExternalDrop();
    int externalDropIndex() const { return externalDropIndex_; }
    lg::Rect externalDropSlotRect() const;
    std::vector<float> currentVisualY() const { return visualY_; }
    bool isAnimatingRows() const {
        return rowAnimation_ < rowAnimationDuration_ || (switchActive_ && switchElapsed_ < kSwitchDuration);
    }
    void beginDropReflow(std::vector<float> fromVisualY, int insertedIndex = -1, float incomingStartY = -1.f);

    // Optional host-provided stable tab identity for guarding captured input across model changes.
    std::function<uint64_t(int)> tabIdentity;

private:
    GlassDragLift reorderLift_;
    bool reduced_ = false;
    enum class Capture { none, row, middle, preview, previewClose };
    lg::Rect bounds_, viewport_, previewFrame_, previewOrigin_;
    lg::Vec2 pointer_{-1000, -1000}, pressOrigin_;
    std::vector<lg::Rect> rows_;
    std::vector<float> visualY_, animationOriginY_;
    std::vector<uint64_t> identities_;
    std::vector<int> dragOrder_;
    int count_ = 0, selected_ = -1, hovered_ = -1;
    int pressed_ = -1, previewTab_ = -1, pendingPreview_ = -1, suppressedPreview_ = -1;
    int externalDropIndex_ = -1;
    lg::Rect externalDropSlot_{};
    Capture capture_ = Capture::none;
    bool dragging_ = false, detached_ = false, modified_ = false, range_ = false;
    bool previewEnabled_ = true, previewAllowed_ = false;
    float scroll_ = 0, maxScroll_ = 0, rowAnimation_ = .16f, rowAnimationDuration_ = .16f;
    float dragStartY_ = 0, dragY_ = 0;
    float pendingTime_ = 0, exitTime_ = 0, glideTime_ = .15f;
    float windowWidth_ = 1200, windowHeight_ = 800;
    bool switchActive_ = false;
    lg::Rect switchPillFrom_{};
    float switchElapsed_ = 0.25f;
    static constexpr float kSwitchDuration = 0.25f;
    lg::Rect visualRow(int index) const;
    lg::Rect currentSelectedSurface(int selectedIndex) const;

    void rebuildRows(bool animate);
    void clearCapture();
    void updateDrag(BrowserToolbar&);
    void updatePreview(float dt);
    lg::Rect previewTarget(int index) const;
    lg::Rect closePreviewRect() const;
    void drawRow(const lg::ElementContext&, lg::DrawList&, const BrowserToolbar&, int index,
                 lg::Rect, bool elevated) const;
    void drawPreview(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, BrowserToolbar&) const;
};

} // namespace safarium
