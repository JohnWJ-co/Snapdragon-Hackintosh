// SPDX-License-Identifier: MIT
#pragma once
// 552/553: 16-bit lanes in B,G,R,A order with 10 bits left-justified.
// 554/555: 10-bit B,G,R in a word, low-to-high. Linear zero=384, one=894.
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cmath>
#if defined(__ARM_NEON) && defined(__AARCH64EL__)
#include <arm_neon.h>
#endif

namespace photos_pixels {
using f16 = _Float16;
struct rgba {
    f16 r, g, b, a;
};
static_assert(sizeof(rgba) == 8, "FP16 intermediate");
inline size_t bytes(unsigned f) {
    return f == 552 || f == 553 ? 8 : f == 554 || f == 555 ? 4 : 0;
}
inline bool srgb(unsigned f) {
    return f == 553 || f == 555;
}
inline float encode(float v) {
    float x = std::fabs(v);
    return std::copysign(x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.f / 2.4f) - 0.055f, v);
}
inline float decode(float v) {
    float x = std::fabs(v);
    return std::copysign(x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f), v);
}
inline uint32_t code(float x, bool gamma, bool alpha = false) {
    if (gamma)
        x = encode(x);
    float v = std::fmax(alpha ? 0.f : -384.f / 510.f, std::fmin(x, alpha ? 1.f : 639.f / 510.f));
    if (std::isnan(x))
        return alpha ? 384u : 0u;
    // Separate single precision steps to preserve the measured half-code rounding.
    volatile float offset = v + 384.f / 510.f;
    volatile float scale = offset * 510.f;
    return static_cast<uint32_t>(scale + 0.5f);
}
inline float uncode(unsigned n, bool gamma, bool alpha = false) {
    float v = (static_cast<int>(n) - 384) * (1.f / 510.f);
    return gamma ? decode(v) : alpha ? std::fmax(0.f, std::fmin(1.f, v)) : v;
}
#if defined(__ARM_NEON) && defined(__AARCH64EL__)
// 554 is linear BGR10 with no stored alpha. Do not fuse multiply/add:
// the original two binary32 rounding points are part of the packing contract.
static inline uint32x4_t linearCodes(float16x4_t h) {
#pragma clang fp contract(off)
    const float32x4_t x = vcvt_f32_f16(h);
    const float32x4_t v = vmaxq_f32(vdupq_n_f32(-384.f / 510.f), vminq_f32(x, vdupq_n_f32(639.f / 510.f)));
    const float32x4_t offset = vaddq_f32(v, vdupq_n_f32(384.f / 510.f));
    const float32x4_t scale = vmulq_n_f32(offset, 510.f);
    const uint32x4_t bits = vcvtq_u32_f32(vaddq_f32(scale, vdupq_n_f32(0.5f)));
    return vandq_u32(vceqq_f32(x, x), bits);
}
static inline uint32x4_t packLinear(uint16x4_t r, uint16x4_t g, uint16x4_t b) {
    return vorrq_u32(linearCodes(vreinterpret_f16_u16(b)),
                     vorrq_u32(vshlq_n_u32(linearCodes(vreinterpret_f16_u16(g)), 10),
                               vshlq_n_u32(linearCodes(vreinterpret_f16_u16(r)), 20)));
}
// Match uncode() exactly, including ignoring the two unused high bits of BGR10_XR.
static inline float16x4_t linearHalf(uint32x4_t words) {
    const auto codes = vreinterpretq_s32_u32(vandq_u32(words, vdupq_n_u32(1023)));
    const auto values = vcvtq_f32_s32(vsubq_s32(codes, vdupq_n_s32(384)));
    return vcvt_f16_f32(vmulq_n_f32(values, 1.f / 510.f));
}
static inline uint16x8_t linearChannel(uint32x4_t lo, uint32x4_t hi) {
    return vreinterpretq_u16_f16(vcombine_f16(linearHalf(lo), linearHalf(hi)));
}
static inline void storeFour(uint8_t *out, uint16x8_t rg, uint16x8_t ba) {
    const auto pairs = vzipq_u32(vreinterpretq_u32_u16(rg), vreinterpretq_u32_u16(ba));
    vst1q_u8(out, vreinterpretq_u8_u32(pairs.val[0]));
    vst1q_u8(out + 16, vreinterpretq_u8_u32(pairs.val[1]));
}
static inline void unpackLinear(const uint8_t *in, uint8_t *out) {
    const auto lo = vreinterpretq_u32_u8(vld1q_u8(in));
    const auto hi = vreinterpretq_u32_u8(vld1q_u8(in + 16));
    const auto r = linearChannel(vshrq_n_u32(lo, 20), vshrq_n_u32(hi, 20));
    const auto g = linearChannel(vshrq_n_u32(lo, 10), vshrq_n_u32(hi, 10));
    const auto b = linearChannel(lo, hi);
    // Interleave in registers and use byte stores even on odd-addressed rows.
    const auto rg = vzipq_u16(r, g);
    const auto ba = vzipq_u16(b, vdupq_n_u16(0x3c00)); // FP16 1.0, no stored alpha.
    storeFour(out, rg.val[0], ba.val[0]);
    storeFour(out + 32, rg.val[1], ba.val[1]);
}
#endif
template <bool photosStore = false>
inline bool convert(unsigned f, bool pack, size_t w, size_t h, const void *src, size_t sStride, size_t sBytes,
                    void *dst, size_t dStride, size_t dBytes) {
    size_t n = bytes(f);
    if (!n || !w || !h || !src || !dst || w > SIZE_MAX / 8)
        return false;
    size_t sc = w * (pack ? 8 : n), dc = w * (pack ? n : 8);
    if (sStride < sc || dStride < dc || sBytes < sc || dBytes < dc || (h - 1) > (sBytes - sc) / sStride ||
        (h - 1) > (dBytes - dc) / dStride)
        return false;
    // Source and destination have distinct owners; intersecting views are unsupported.
    uintptr_t s = reinterpret_cast<uintptr_t>(src), d = reinterpret_cast<uintptr_t>(dst);
    size_t sn = (h - 1) * sStride + sc, dn = (h - 1) * dStride + dc;
    if (sn > UINTPTR_MAX - s || dn > UINTPTR_MAX - d || (s < d + dn && d < s + sn))
        return false;
    bool gamma = srgb(f);
    for (size_t y = 0; y < h; y++) {
        auto in = static_cast<const uint8_t *>(src) + y * sStride;
        auto out = static_cast<uint8_t *>(dst) + y * dStride;
        size_t x = 0;
#if defined(__ARM_NEON) && defined(__AARCH64EL__)
        if constexpr (photosStore) {
            if (pack && f == 554 && !(reinterpret_cast<uintptr_t>(in) & 1u)) {
                for (; x + 8 <= w; x += 8) {
                    const uint16x8x4_t p = vld4q_u16(reinterpret_cast<const uint16_t *>(in + 8 * x));
                    const uint32x4_t a =
                        packLinear(vget_low_u16(p.val[0]), vget_low_u16(p.val[1]), vget_low_u16(p.val[2]));
                    const uint32x4_t b =
                        packLinear(vget_high_u16(p.val[0]), vget_high_u16(p.val[1]), vget_high_u16(p.val[2]));
                    vst1q_u8(out + 4 * x, vreinterpretq_u8_u32(a));
                    vst1q_u8(out + 4 * x + 16, vreinterpretq_u8_u32(b));
                }
            } else if (!pack && f == 554) {
                for (; x + 8 <= w; x += 8)
                    unpackLinear(in + 4 * x, out + 8 * x);
            }
        }
#endif
        for (; x < w; x++) {
            rgba a{};
            if (pack) {
                std::memcpy(&a, in + 8 * x, 8);
                uint64_t b = code(a.b, gamma), g = code(a.g, gamma), r = code(a.r, gamma),
                         alpha = code(a.a, false, true);
                uint64_t word =
                    n == 8 ? (b << 6) | (g << 22) | (r << 38) | (alpha << 54) : b | (g << 10) | (r << 20);
                std::memcpy(out + n * x, &word, n);
            } else {
                uint64_t v = 0;
                std::memcpy(&v, in + n * x, n);
                unsigned off = n == 8 ? 6 : 0, step = n == 8 ? 16 : 10;
                a.b = uncode((v >> off) & 1023u, gamma);
                a.g = uncode((v >> (off + step)) & 1023u, gamma);
                a.r = uncode((v >> (off + 2 * step)) & 1023u, gamma);
                a.a = n == 8 ? uncode((v >> 54) & 1023u, false, true) : 1.f;
                std::memcpy(out + 8 * x, &a, 8);
            }
        }
    }
    return true;
}
} // namespace photos_pixels
