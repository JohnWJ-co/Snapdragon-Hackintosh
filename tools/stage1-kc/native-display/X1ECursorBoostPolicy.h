// SPDX-License-Identifier: MIT
// T5: Distinguish real cursor movement/visibility changes from redundant swap/parameter updates
// so idle window refreshes do not hold GPU DCVS at boost frequency.
#pragma once

#include <stdint.h>

struct X1ECursorBoostState {
    int32_t  lastX = -1;
    int32_t  lastY = -1;
    bool     lastVisible = false;
    bool     initialized = false;
    uint64_t realChanges = 0;
    uint64_t redundantSkips = 0;
};

static inline bool x1eShouldBoostCursorUpdate(X1ECursorBoostState &st, int32_t x, int32_t y, bool visible)
{
    if (!st.initialized) {
        st.initialized = true;
        st.lastX = x;
        st.lastY = y;
        st.lastVisible = visible;
        st.realChanges++;
        return true;
    }
    if (st.lastX != x || st.lastY != y || st.lastVisible != visible) {
        st.lastX = x;
        st.lastY = y;
        st.lastVisible = visible;
        st.realChanges++;
        return true;
    }
    st.redundantSkips++;
    return false;
}
