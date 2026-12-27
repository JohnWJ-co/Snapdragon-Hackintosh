// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for X1ECdspIdlePolicy.h (ASan/UBSan, C++17).

#include "X1ECdspIdlePolicy.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    // Hardware IPCC IRQ active -> immediate 500 ms safety sweep regardless of idle_iters
    assert(x1e_cdsp_idle_wait_ms(true, 0u) == 500u);
    assert(x1e_cdsp_idle_wait_ms(true, 1u) == 500u);
    assert(x1e_cdsp_idle_wait_ms(true, 100u) == 500u);
    assert(x1e_cdsp_idle_wait_ms(true, UINT32_MAX) == 500u);

    // Polling fallback -> smooth exponential backoff 5 -> 10 -> 20 -> 40 -> 80 -> 100 ms
    assert(x1e_cdsp_idle_wait_ms(false, 0u) == 5u);
    assert(x1e_cdsp_idle_wait_ms(false, 1u) == 10u);
    assert(x1e_cdsp_idle_wait_ms(false, 2u) == 20u);
    assert(x1e_cdsp_idle_wait_ms(false, 3u) == 40u);
    assert(x1e_cdsp_idle_wait_ms(false, 4u) == 80u);
    assert(x1e_cdsp_idle_wait_ms(false, 5u) == 100u);
    assert(x1e_cdsp_idle_wait_ms(false, 6u) == 100u);
    assert(x1e_cdsp_idle_wait_ms(false, 1000u) == 100u);
    assert(x1e_cdsp_idle_wait_ms(false, UINT32_MAX) == 100u);

    puts("test_cdsp_idle_policy: all assertions passed");
    return 0;
}
