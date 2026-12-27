// SPDX-License-Identifier: MIT
// The fast conversion must give the same bytes as the plain formulas, for any width and for the extreme colours.
#include "daemon/X1EPixelConvert.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>

static void plain(const uint8_t *src, size_t stride, uint8_t *dy, uint8_t *duv, size_t dst, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t *p = src + y * stride + 4 * x;
            dy[y * dst + x] = uint8_t(((47 * p[2] + 157 * p[1] + 16 * p[0] + 128) >> 8) + 16);
        }
    for (uint32_t y = 0; y < h / 2; ++y)
        for (uint32_t x = 0; x < w / 2; ++x) {
            const uint8_t *p = src + 2 * y * stride + 8 * x, *q = p + stride;
            const int b = (p[0] + p[4] + q[0] + q[4]) >> 2, g = (p[1] + p[5] + q[1] + q[5]) >> 2,
                      r = (p[2] + p[6] + q[2] + q[6]) >> 2;
            duv[y * dst + 2 * x] = uint8_t(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            duv[y * dst + 2 * x + 1] = uint8_t(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
}

int main() {
    uint32_t seed = 1;
    const auto next = [&] { return seed = seed * 1664525u + 1013904223u, uint8_t(seed >> 24); };
    for (uint32_t w : {2u, 3u, 14u, 16u, 17u, 18u, 62u, 64u, 65u, 1512u, 1513u, 3024u})
        for (uint32_t h : {2u, 3u, 4u, 34u, 35u})
            for (int kind = 0; kind < 3; ++kind) { /* any bytes, only 0 and 255, one flat colour */
                const size_t stride = 4u * w + 64u, dst = w + 32u;
                std::vector<uint8_t> src(stride * h), y1(dst * h, 7), y2(y1), c1(dst * h / 2, 9), c2(c1);
                const uint8_t flat = next();
                for (auto &v : src) v = kind == 0 ? next() : kind == 1 ? (next() & 1 ? 255 : 0) : flat;
                plain(src.data(), stride, y1.data(), c1.data(), dst, w, h);
                x1e_px::bgraTo420v(src.data(), stride, y2.data(), dst, c2.data(), dst, w, h);
                assert(y1 == y2 && c1 == c2); /* also: nothing is written past the picture */
            }
    const uint32_t w = 3024, h = 1890;
    std::vector<uint8_t> src(size_t(4) * w * h, 90), y(size_t(w) * h), c(size_t(w) * h / 2);
    const auto time = [&](auto &&f) {
        const auto t = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; ++i) f();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count() / 20;
    };
    const double fast = time([&] { x1e_px::bgraTo420v(src.data(), 4 * w, y.data(), w, c.data(), w, w, h); });
    const double slow = time([&] { plain(src.data(), 4 * w, y.data(), c.data(), w, w, h); });
    std::printf("pixel conversion: same bytes; %ux%u in %.2f ms, plain loops %.2f ms\n", w, h, fast, slow);
}
