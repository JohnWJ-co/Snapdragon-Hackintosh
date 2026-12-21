// SPDX-License-Identifier: MIT AND BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Compute mip stores adapted from UniXNU/NativeMetal 24d1597 (see LICENSE.NativeMetal).
#pragma once

#include <cstdint>
#include <cstring>

namespace x1e_mip {

// Local reflection extension. The pinned v59 frontend has no mip-table binding.
// Keep the Native Metal single-texture slot and ABI for the first texture.
constexpr uint32_t binding = 11;
constexpr uint32_t textures = 128;
constexpr uint32_t levels = 16;
constexpr uint32_t first = 232;
constexpr uint32_t afterTier1 = 1280;

// v59 uses 0..199 for ordinary descriptors, 256..1279 for argument buffers.
// Never change these ranges without reviewing the matching static assertions.
constexpr uint32_t slot(uint32_t ordinal) {
    return ordinal < 3 ? first - ordinal * levels : afterTier1 + (ordinal - 3) * levels;
}
static_assert(slot(textures - 1) + levels <= UINT16_MAX);

struct Layout {
    uint16_t base[textures];
    uint16_t count;

    // Require a contiguous sequence of whole, non-overlapping tables even
    // when the reflection was loaded from the disk cache.
    bool append(uint32_t texture, uint32_t start, uint32_t length) {
        if (texture >= textures || base[texture] || count >= textures ||
            length != levels || start != slot(count)) return false;
        base[texture] = static_cast<uint16_t>(start);
        ++count;
        return true;
    }

    uint32_t end() const {
        return count == 0 ? 0 : (count <= 3 ? first : slot(count - 1)) + levels;
    }

    bool matches(const Layout &other) const {
        return count == other.count && (!count || std::memcmp(base, other.base, sizeof(base)) == 0);
    }
};

} // namespace x1e_mip
