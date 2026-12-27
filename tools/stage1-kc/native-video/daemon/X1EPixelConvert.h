// SPDX-License-Identifier: MIT
// BGRA screen pictures to the encoder's 4:2:0 video range (BT.709), both planes in one pass over the picture.
#pragma once

#include <cstddef>
#include <cstdint>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace x1e_px {

inline uint8_t luma(int b, int g, int r) {
    return uint8_t(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
}

/* Every four pixels share one chroma sample. An odd last column or row has only luma. */
inline void bgraTo420v(const uint8_t *src, size_t srcStride, uint8_t *dstY, size_t yStride,
                       uint8_t *dstUV, size_t uvStride, uint32_t width, uint32_t height) {
    const uint32_t evenW = width & ~1u, evenH = height & ~1u;
    for (uint32_t y = 0; y < evenH; y += 2u) {
        const uint8_t *s0 = src + size_t(y) * srcStride, *s1 = s0 + srcStride;
        uint8_t *y0 = dstY + size_t(y) * yStride, *y1 = y0 + yStride, *uv = dstUV + size_t(y / 2u) * uvStride;
        uint32_t x = 0;
#if defined(__aarch64__)
        const auto luma16 = [](const uint8x16x4_t &p) {
            const uint8x8_t kr = vdup_n_u8(47), kg = vdup_n_u8(157), kb = vdup_n_u8(16);
            const uint16x8_t lo = vmlal_u8(vmlal_u8(vmull_u8(vget_low_u8(p.val[2]), kr), vget_low_u8(p.val[1]), kg),
                                           vget_low_u8(p.val[0]), kb);
            const uint16x8_t hi = vmlal_u8(vmlal_u8(vmull_u8(vget_high_u8(p.val[2]), kr), vget_high_u8(p.val[1]), kg),
                                           vget_high_u8(p.val[0]), kb);
            return vaddq_u8(vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)), vdupq_n_u8(16));
        };
        const auto mean = [](uint8x16_t a, uint8x16_t b) { return vshrn_n_u16(vpadalq_u8(vpaddlq_u8(a), b), 2); };
        const auto part = [](uint8x8_t v, uint8_t k) { return vreinterpretq_s16_u16(vmull_u8(v, vdup_n_u8(k))); };
        const auto centred = [](int16x8_t v) { return vadd_u8(vreinterpret_u8_s8(vrshrn_n_s16(v, 8)), vdup_n_u8(128)); };
        for (; x + 16u <= evenW; x += 16u) {
            const uint8x16x4_t a = vld4q_u8(s0 + 4u * x), b = vld4q_u8(s1 + 4u * x);
            vst1q_u8(y0 + x, luma16(a));
            vst1q_u8(y1 + x, luma16(b));
            const uint8x8_t mb = mean(a.val[0], b.val[0]), mg = mean(a.val[1], b.val[1]), mr = mean(a.val[2], b.val[2]);
            uint8x8x2_t c;
            c.val[0] = centred(vsubq_s16(vsubq_s16(part(mb, 112), part(mr, 26)), part(mg, 87)));
            c.val[1] = centred(vsubq_s16(vsubq_s16(part(mr, 112), part(mg, 102)), part(mb, 10)));
            vst2_u8(uv + x, c);
        }
#endif
        for (; x < evenW; x += 2u) {
            const uint8_t *p = s0 + 4u * x, *q = s1 + 4u * x;
            y0[x] = luma(p[0], p[1], p[2]);
            y0[x + 1u] = luma(p[4], p[5], p[6]);
            y1[x] = luma(q[0], q[1], q[2]);
            y1[x + 1u] = luma(q[4], q[5], q[6]);
            const int b = (p[0] + p[4] + q[0] + q[4]) >> 2;
            const int g = (p[1] + p[5] + q[1] + q[5]) >> 2;
            const int r = (p[2] + p[6] + q[2] + q[6]) >> 2;
            uv[x] = uint8_t(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            uv[x + 1u] = uint8_t(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = y < evenH ? evenW : 0u; x < width; ++x) {
            const uint8_t *p = src + size_t(y) * srcStride + 4u * x;
            dstY[size_t(y) * yStride + x] = luma(p[0], p[1], p[2]);
        }
}

} // namespace x1e_px
