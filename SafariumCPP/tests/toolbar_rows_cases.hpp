#pragma once

#include "toolbar_rows.hpp"
#include <stdexcept>

inline void runToolbarRowsTests() {
    auto check = [](bool ok, const char* message) {
        if (!ok) throw std::runtime_error(message);
    };
    safarium::ToolbarRows cache;
    for (int width : {5, 8, 15, 64, 73, 2400}) {
        const int stride = width * 4;
        std::vector<uint8_t> rows(12 * stride);
        for (int y = 0; y < 12; ++y) {
            for (int x = 0; x < width; ++x) {
                const int i = y * stride + 4*x;
                const int u = (x / 8) % 2 ? x : 0;
                rows[i] = uint8_t(u + y);
                rows[i+1] = uint8_t(u * 13);
                rows[i+2] = uint8_t(2*y);
                rows[i+3] = uint8_t(255 - y);
            }
        }
        std::vector<uint8_t> strip(rows.size());
        auto restore = [&](int y, int x = 0) {
            return cache.restore(y, x, width, 12, strip.data(), rows.data(), 0, 0);
        };
        cache.store(100, 0, width, rows.data(), 12);
        cache.store(9000, 0, width, rows.data(), 6);
        check(restore(9006) == 6 && restore(8999) == 0, "Toolbar history must not bridge an unseen range");
        check(restore(112) == 12 && strip == rows, "Toolbar scanlines must round-trip losslessly");
        check(restore(107) == 7 && restore(112) == 12 && strip == rows,
              "Reversals must not consume toolbar pixels");
        check(restore(112, 2) == 12 &&
              !std::memcmp(strip.data(), rows.data() + 8, stride - 8) &&
              !std::memcmp(strip.data() + 2*stride - 8, rows.data() + stride - 8, 8),
              "A pan must shift the image and fill the newly exposed edge");
        check(cache.agrees(100, 0, width, rows.data(), 12, 0, 0), "Valid paint rejected after a jump");
        rows[4*stride+2] ^= 0xff;
        check(!cache.agrees(100, 0, width, rows.data(), 12, 0, 0), "Repainted content reused a stale strip");
        cache.store(104, 0, width, rows.data() + 4*stride, 1);
        check(restore(112) == 12 && strip == rows, "Repainting a row must replace the old pixels");
    }
    // Fixed-header scroll: rows stored at (offset + fixedH) stay hidden behind the fixed header
    // until scroll offset clears fixedH, then emerge seamlessly into the toolbar strip.
    {
        safarium::ToolbarRows fixedCache;
        const int width = 32, stride = width * 4, fixedH = 20, depth = 12;
        std::vector<uint8_t> darkCard(16 * stride, 24);
        std::vector<uint8_t> whiteBg(16 * stride, 255);
        std::vector<uint8_t> strip(depth * stride, 0);
        fixedCache.store(0 + fixedH, 0, width, darkCard.data(), 16);
        check(fixedCache.restore(10, 0, width, depth, strip.data(), whiteBg.data(), 0, 0) == 0,
              "Content still behind fixed header must not emerge above toolbar early");
        check(fixedCache.restore(20, 0, width, depth, strip.data(), whiteBg.data(), 0, 0) == 0,
              "Content at exact fixed header seam must not emerge early");
        check(fixedCache.restore(26, 0, width, depth, strip.data(), whiteBg.data(), 0, 0) == 6 &&
              strip[(depth - 1) * stride] == 24,
              "Content clearing fixed header must emerge into toolbar strip at exact timing");
        check(fixedCache.restore(32, 0, width, depth, strip.data(), whiteBg.data(), 0, 0) == depth &&
              strip[0] == 24,
              "Full toolbar depth fills with exact content rows after fixed header clears");
    }
}
