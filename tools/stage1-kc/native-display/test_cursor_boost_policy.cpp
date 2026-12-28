// SPDX-License-Identifier: MIT
#include "X1ECursorBoostPolicy.h"
#include <cassert>
#include <cstdio>

int main()
{
    X1ECursorBoostState st{};
    // First update initializes and boosts
    assert(x1eShouldBoostCursorUpdate(st, 100, 200, true));
    assert(st.realChanges == 1 && st.redundantSkips == 0);
    // Repeated identical position & visibility must NOT boost
    for (int i = 0; i < 100; ++i)
        assert(!x1eShouldBoostCursorUpdate(st, 100, 200, true));
    assert(st.realChanges == 1 && st.redundantSkips == 100);
    // Moving X boosts
    assert(x1eShouldBoostCursorUpdate(st, 101, 200, true));
    assert(st.realChanges == 2 && st.redundantSkips == 100);
    // Moving Y boosts
    assert(x1eShouldBoostCursorUpdate(st, 101, 205, true));
    assert(st.realChanges == 3 && st.redundantSkips == 100);
    // Visibility change boosts
    assert(x1eShouldBoostCursorUpdate(st, 101, 205, false));
    assert(st.realChanges == 4 && st.redundantSkips == 100);
    // Repeated hidden identical state does NOT boost
    assert(!x1eShouldBoostCursorUpdate(st, 101, 205, false));
    assert(st.realChanges == 4 && st.redundantSkips == 101);
    std::puts("PASS: X1ECursorBoostPolicy (real change vs redundant skip counters)");
    return 0;
}
