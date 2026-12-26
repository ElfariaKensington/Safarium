#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace safarium {

// Four premultiplied channels. Source rows may have padding on native surfaces.
inline void downscaleThumbnailPixels(const uint8_t* src, size_t stride, int sw, int sh,
                                     uint8_t* dst, int dw, int dh, bool swapRedBlue) {
    const double scaleX = double(sw) / double(dw);
    const double scaleY = double(sh) / double(dh);
    struct Range { int begin, end; };
    // A fractional boundary includes the edge pixel in both adjacent boxes.
    auto range = [](int i, double scale, int limit) {
        const int first = std::clamp(int(std::floor(i * scale)), 0, limit - 1);
        return Range{first, std::clamp(int(std::ceil((i + 1) * scale)), first + 1, limit)};
    };
    std::vector<Range> spans(dw);
    for (int x = 0; x < dw; ++x) spans[x] = range(x, scaleX, sw);

    const size_t rowBytes = size_t(sw) * 4u;
    std::vector<uint32_t> columns(rowBytes);
    for (int y = 0; y < dh; ++y) {
        const auto [y0, y1] = range(y, scaleY, sh);
        // Keep full precision until both axes have been summed.
        std::copy_n(src + size_t(y0) * stride, rowBytes, columns.begin());
        for (int sy = y0 + 1; sy < y1; ++sy) {
            const uint8_t* row = src + size_t(sy) * stride;
            for (size_t i = 0; i < rowBytes; ++i) columns[i] += row[i];
        }
        for (int x = 0; x < dw; ++x) {
            const auto [x0, x1] = spans[x];
            uint32_t c0 = 0, g = 0, c2 = 0, a = 0;
            for (int sx = x0; sx < x1; ++sx) {
                const uint32_t* p = columns.data() + size_t(sx) * 4u;
                c0 += p[0]; g += p[1]; c2 += p[2]; a += p[3];
            }
            const uint32_t n = uint32_t(x1 - x0) * uint32_t(y1 - y0);
            dst[0] = uint8_t((swapRedBlue ? c2 : c0) / n);
            dst[1] = uint8_t(g / n);
            dst[2] = uint8_t((swapRedBlue ? c0 : c2) / n);
            dst[3] = uint8_t(a / n);
            dst += 4;
        }
    }
}

} // namespace safarium
