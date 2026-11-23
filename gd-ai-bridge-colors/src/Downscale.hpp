#pragma once
// Pure pixel code (no game types), so it can be tested on its own.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace capture {
    struct Image {
        int width = 0, height = 0;
        std::vector<uint8_t> rgb;  // width * height * 3, top row first
    };

    // `rgba` is what glReadPixels gives: w * h pixels, 4 bytes each, BOTTOM row first.
    // Returns the picture right side up, RGB, shrunk (box filter) to at most maxWidth pixels wide.
    inline Image downscaleFlip(uint8_t const* rgba, int w, int h, int maxWidth) {
        Image out;
        if (w <= 0 || h <= 0 || !rgba) return out;
        int outW = std::max(1, std::min(maxWidth, w));
        int outH = std::max(1, static_cast<int>(std::lround(static_cast<double>(h) * outW / w)));
        out.width = outW;
        out.height = outH;
        out.rgb.resize(static_cast<size_t>(outW) * outH * 3);
        for (int oy = 0; oy < outH; oy++) {
            int y0 = static_cast<int>(static_cast<int64_t>(oy) * h / outH);
            int y1 = std::max(y0 + 1, static_cast<int>(static_cast<int64_t>(oy + 1) * h / outH));
            for (int ox = 0; ox < outW; ox++) {
                int x0 = static_cast<int>(static_cast<int64_t>(ox) * w / outW);
                int x1 = std::max(x0 + 1, static_cast<int>(static_cast<int64_t>(ox + 1) * w / outW));
                uint32_t r = 0, g = 0, b = 0, n = 0;
                for (int y = y0; y < y1; y++) {
                    int srcRow = h - 1 - y;  // flip: output row 0 is the top of the screen
                    auto p = rgba + (static_cast<size_t>(srcRow) * w + x0) * 4;
                    for (int x = x0; x < x1; x++, p += 4) {
                        r += p[0]; g += p[1]; b += p[2];
                        n++;
                    }
                }
                auto o = &out.rgb[(static_cast<size_t>(oy) * outW + ox) * 3];
                o[0] = static_cast<uint8_t>((r + n / 2) / n);
                o[1] = static_cast<uint8_t>((g + n / 2) / n);
                o[2] = static_cast<uint8_t>((b + n / 2) / n);
            }
        }
        return out;
    }
}
