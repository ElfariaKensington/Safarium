#pragma once

#include "math_types.hpp"
#include <algorithm>
#include <cstddef>

namespace safarium {

// AppKit screen points. The last tile is Trash, preceded by the folder
// stacks. A hidden Dock still has a landing point along its configured edge.
struct DownloadDockLayout {
    enum Side { Bottom, Left, Right } side;
    double tile;
    std::size_t applications;
    bool showsRecent;
    std::size_t stacks;
    std::size_t downloads;

    lg::Vec2 target(lg::Rect frame, lg::Rect visible) const {
        const double size = std::clamp(tile > 0 ? tile : 48., 16., 128.);
        const double length = side == Bottom ? frame.w : frame.h;
        const double separators = showsRecent ? 36. : 22.;
        const double slots = applications + stacks + 1;
        const double pitch = std::min(size + 4., std::max(1., (length - separators - 40.) / slots));
        const double fromEnd = downloads < stacks ? stacks - downloads + .5 : (stacks ? 1.5 : .5);
        const float offset = float((slots * .5 - fromEnd) * pitch + separators * .5);
        const double margin = side == Left ? visible.x - frame.x :
                               side == Right ? frame.right() - visible.right() :
                                               visible.y - frame.y;
        const float inset = margin > 2 ? float(margin * .5) : 1.f;
        if (side == Bottom)
            return {frame.center().x + offset, frame.y + inset};
        return {side == Left ? frame.x + inset : frame.right() - inset,
                frame.center().y - offset};
    }
};

} // namespace safarium
