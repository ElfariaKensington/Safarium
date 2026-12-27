#pragma once
#include "elements.hpp"

namespace safarium {

// Some dialogs dispatch to their controls before handing the background
// press to ModalSheet. Keep routing the drag even over a control or outside.
inline void continueSheetDrag(lg::ModalSheet& sheet, const lg::InputEvent& e) {
    using E = lg::InputEvent;
    if (e.type == E::MouseMove || e.type == E::MouseUp || e.type == E::FocusLost || e.type == E::Cancel)
        sheet.input(e);
}

// A motion-only container for cards that already paint their own glass,
// backdrop and entrance. ModalSheet owns capture and transforms the complete
// surface, including text, images and clips, around the card's resting center.
class GlassDialog {
    lg::ModalSheet sheet_;

public:
    GlassDialog() {
        sheet_.dimBackdrop = false;
        sheet_.drawGlassBacking = false;
        sheet_.margin = 0;
    }

    bool animating() const { return sheet_.animating(); }
    void cancel() { sheet_.input(lg::InputEvent::signal(lg::InputEvent::Cancel)); }

    // The caller forwards only background presses, after testing controls.
    void input(const lg::InputEvent& e) {
        using E = lg::InputEvent;
        if (e.type == E::MouseDown) sheet_.input(e);
        else continueSheetDrag(sheet_, e);
    }

    template<class Paint>
    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect card, Paint paint) {
        // The card may be centered in a pane beside a sidebar. Only the
        // container uses this viewport. Paint retains the window coordinates.
        auto layout = ctx;
        layout.vpW = 2 * card.center().x;
        layout.vpH = 2 * card.center().y;
        sheet_.size = {card.w, card.h};
        if (!sheet_.isOpen()) {
            // Present the empty container before attaching the card. Its
            // entrance is complete even if the first drag starts immediately.
            sheet_.open();
            layout.time = 0;
            sheet_.draw(layout, out);
        }
        // Keep frame deltas unchanged on the already-presented sheet's clock.
        layout.time = ctx.time + 1.f;
        sheet_.content = [&](const auto&, auto&, auto, auto) { paint(); };
        sheet_.draw(layout, out);
        sheet_.content = {};
    }
};

} // namespace safarium
