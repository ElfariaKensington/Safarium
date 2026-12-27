#pragma once

#include "renderer.hpp"
#include <algorithm>
#include <vector>

namespace safarium {

// A small site mark keeps its own outline. Touch artwork and monogram
// tiles have a separate layout and never supply a background here.
struct SiteFavicon {
    lg::Image original, onDark;

    explicit operator bool() const { return bool(original); }

    static SiteFavicon fromImage(lg::Image image, bool darkMark) {
        SiteFavicon icon{image, {}};
        if (!image || !darkMark) return icon;
        // Invert a dark monochrome mark in premultiplied space. Keep the
        // exact alpha mask, including antialiased edges and interior holes.
        const auto source = image.pixels();
        std::vector<uint8_t> pixels(source.begin(), source.end());
        for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
            const int alpha = pixels[i + 3];
            for (size_t c = i; c < i + 3; ++c)
                pixels[c] = uint8_t(std::max(0, alpha - pixels[c]));
        }
        icon.onDark = lg::Image::fromPixels(image.width(), image.height(), pixels, lg::PixelFormat::PremultipliedRGBA8);
        return icon;
    }

    void draw(lg::DrawList& out, lg::Rect frame, bool dark, int tier = 1,
              lg::Vec4 clip = {}, float opacity = 1.f) const {
        if (!original) return;
        lg::ImageStyle style;
        style.layer = tier == 0 ? lg::ImageLayer::Backdrop : tier == 1 ? lg::ImageLayer::Main : lg::ImageLayer::Overlay;
        style.scale = lg::ImageScale::Fit;
        style.clipRect = clip;
        style.opacity = opacity;
        out.drawImage(dark && onDark ? onDark : original, frame, style);
    }
};

} // namespace safarium
