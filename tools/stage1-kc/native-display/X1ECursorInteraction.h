// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

// Determine whether cursor parameter updates represent genuine user interaction
// (position or visibility change) rather than redundant idle swaps/refreshes.
static inline bool x1eCursorParamChanged(int32_t prevX, int32_t prevY, bool prevVisible,
                                         int32_t newX, int32_t newY, bool newVisible)
{
    return prevX != newX || prevY != newY || prevVisible != newVisible;
}

static inline bool x1eCursorSwapChanged(int32_t prevOffsetX, int32_t prevOffsetY, bool prevVisible,
                                        int32_t newOffsetX, int32_t newOffsetY, bool newVisible)
{
    return prevOffsetX != newOffsetX || prevOffsetY != newOffsetY || prevVisible != newVisible;
}
