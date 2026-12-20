// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace x1e_video {

// Qualcomm Iris VPU33 hardware encoder frame dimension bounds.
inline constexpr uint32_t kVpu33MinWidth  = 128u;
inline constexpr uint32_t kVpu33MinHeight = 128u;
inline constexpr uint32_t kVpu33MaxWidth  = 4096u;
inline constexpr uint32_t kVpu33MaxHeight = 2176u;

inline constexpr uint32_t kCodecHevc = 0x68766331u; // 'hvc1'
inline constexpr uint32_t kCodecAvc  = 0x61766331u; // 'avc1'

inline constexpr bool isVpu33Codec(uint32_t codec) noexcept {
    return codec == kCodecHevc || codec == kCodecAvc;
}

inline constexpr bool exceedsVpu33MaxSize(uint32_t width, uint32_t height) noexcept {
    return width > kVpu33MaxWidth || height > kVpu33MaxHeight;
}

inline constexpr bool isVpu33HwSizeOk(uint32_t width, uint32_t height) noexcept {
    return width >= kVpu33MinWidth && width <= kVpu33MaxWidth &&
           height >= kVpu33MinHeight && height <= kVpu33MaxHeight &&
           (width & 1u) == 0u && (height & 1u) == 0u;
}

// Fast-fail oversize HEVC/AVC sessions when VPU33 HW encoding is active
// instead of falling back to slow software encoding on unsupported sizes
// (e.g. capability probes such as 2560x2560 or 3840x3840).
inline constexpr bool shouldFastFailOversize(int tileMode,
                                             uint32_t codec,
                                             uint32_t width,
                                             uint32_t height) noexcept {
    return tileMode != 0 && isVpu33Codec(codec) &&
           exceedsVpu33MaxSize(width, height);
}

} // namespace x1e_video
