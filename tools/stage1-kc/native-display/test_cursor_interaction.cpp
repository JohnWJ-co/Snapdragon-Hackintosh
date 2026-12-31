// SPDX-License-Identifier: MIT
// Host unit test for X1ECursorInteraction.h (Issue #82).
// Build: clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
//        tools/stage1-kc/native-display/test_cursor_interaction.cpp -o /tmp/test_cursor_interaction && /tmp/test_cursor_interaction

#include "X1ECursorInteraction.h"

#include <assert.h>
#include <stdio.h>

int main()
{
    // Unchanged cursor parameter updates must not count as user interaction.
    assert(!x1eCursorParamChanged(100, 200, true, 100, 200, true));
    assert(!x1eCursorParamChanged(0, 0, false, 0, 0, false));
    assert(!x1eCursorParamChanged(-12, 340, true, -12, 340, true));

    // Position or visibility change must count as user interaction.
    assert(x1eCursorParamChanged(100, 200, true, 101, 200, true));
    assert(x1eCursorParamChanged(100, 200, true, 100, 201, true));
    assert(x1eCursorParamChanged(100, 200, true, 100, 200, false));
    assert(x1eCursorParamChanged(100, 200, false, 100, 200, true));
    assert(x1eCursorParamChanged(-12, 340, false, 0, 0, true));

    // Unchanged cursor swap offset while already visible must not boost.
    assert(!x1eCursorSwapChanged(50, 60, true, 50, 60, true));
    assert(!x1eCursorSwapChanged(-5, 10, false, -5, 10, false));

    // Offset change or becoming visible must boost.
    assert(x1eCursorSwapChanged(50, 60, true, 51, 60, true));
    assert(x1eCursorSwapChanged(50, 60, true, 50, 59, true));
    assert(x1eCursorSwapChanged(50, 60, false, 50, 60, true));
    assert(x1eCursorSwapChanged(50, 60, true, 50, 60, false));

    printf("PASS: test_cursor_interaction (14 checks)\n");
    return 0;
}
