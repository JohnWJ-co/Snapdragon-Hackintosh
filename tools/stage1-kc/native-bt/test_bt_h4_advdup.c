// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host test for the content based advertising duplicate filter in X1EBtH4.
// cc -std=gnu11 -fsanitize=address,undefined -I. test_bt_h4_advdup.c X1EBtH4.c -o t && ./t

#include "X1EBtH4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static struct x1e_bt_h4 h4;
static uint8_t uart[300], host[300];
static size_t uart_len, host_len;
static unsigned uarts, hosts;

static uint64_t now_ms(void *c) { (void)c; return 1000u; }
static int to_uart(void *c, const uint8_t *d, size_t n)
{
    (void)c;
    if (d[0] == 1u) { memcpy(uart, d, n); uart_len = n; uarts++; }
    return 0;
}
static int to_host(void *c, const uint8_t *d, size_t n)
{
    (void)c; memcpy(host, d, n); host_len = n; hosts++;
    return 0;
}

static void complete(uint16_t op)
{
    const uint8_t e[] = {4, 0x0E, 4, 1, (uint8_t)op, (uint8_t)(op >> 8), 0};
    x1e_bt_h4_feed_rx(&h4, e, sizeof(e));
}

static void scan(bool ext, uint8_t enable, uint8_t filter)
{
    const uint8_t l[] = {1, 0x0C, 0x20, 2, enable, filter};
    const uint8_t x[] = {1, 0x42, 0x20, 6, enable, filter, 0, 0, 0, 0};
    x1e_bt_h4_feed_tx(&h4, ext ? x : l, ext ? sizeof(x) : sizeof(l));
    complete(ext ? 0x2042u : 0x200Cu);
}

// Returns whether the host got it, byte for byte.
static bool legacy(uint8_t type, uint8_t who, const uint8_t *data, uint8_t n, int8_t rssi)
{
    uint8_t e[64] = {4, 0x3E, (uint8_t)(12u + n), 2, 1, type, 1, who, 2, 3, 4, 5, 6, n};
    memcpy(e + 14, data, n);
    e[14 + n] = (uint8_t)rssi;
    const unsigned before = hosts;
    x1e_bt_h4_feed_rx(&h4, e, 15u + n);
    CHECK(hosts == before || (host_len == 15u + n && !memcmp(host, e, host_len)));
    return hosts != before;
}

static bool extended(uint16_t type, uint8_t who, uint8_t sid, const uint8_t *data, uint8_t n, int8_t rssi)
{
    uint8_t e[300] = {4, 0x3E, (uint8_t)(26u + n), 0x0D, 1, (uint8_t)type, (uint8_t)(type >> 8), 1, who, 2, 3, 4, 5, 6,
                      1, 0, sid, 0x7F, (uint8_t)rssi};
    e[28] = n;
    memcpy(e + 29, data, n);
    const unsigned before = hosts;
    x1e_bt_h4_feed_rx(&h4, e, 29u + n);
    CHECK(hosts == before || (host_len == 29u + n && !memcmp(host, e, host_len)));
    return hosts != before;
}

int main(void)
{
    const struct x1e_bt_h4_ops ops = {.emit_to_uart = to_uart, .emit_to_host = to_host, .now_ms = now_ms};
    const uint8_t near[] = {6, 0xFF, 0x4C, 0, 0x10, 1, 0x20}, drop[] = {6, 0xFF, 0x4C, 0, 0x05, 1, 0x20};
    x1e_bt_h4_init(&h4, &ops, true, true, false);

    // filter off: everything passes and the command is untouched
    scan(false, 1, 0);
    CHECK(uart_len == 6u && uart[4] == 1u && uart[5] == 0u);
    CHECK(legacy(0, 1, near, sizeof(near), -40) && legacy(0, 1, near, sizeof(near), -40));
    CHECK(h4.stats.adv_reports == 0u);

    // filter on: the controller is asked for all reports; repeats are dropped, changed data and other senders are not
    scan(false, 0, 0);
    scan(false, 1, 1);
    CHECK(uart[4] == 1u && uart[5] == 0u && uart_len == 6u);
    CHECK(legacy(0, 1, near, sizeof(near), -40));
    CHECK(!legacy(0, 1, near, sizeof(near), -40));
    CHECK(!legacy(0, 1, near, sizeof(near), -70)); // RSSI does not count
    CHECK(legacy(0, 1, drop, sizeof(drop), -40));  // same sender, AirDrop starts: this is what got lost before
    CHECK(!legacy(0, 1, drop, sizeof(drop), -40) && !legacy(0, 1, near, sizeof(near), -40));
    CHECK(legacy(4, 1, near, sizeof(near), -40)); // scan response is a report of its own
    CHECK(legacy(0, 2, near, sizeof(near), -40));
    CHECK(legacy(0, 3, near, 0, -40) && !legacy(0, 3, near, 0, -40));
    CHECK(h4.stats.adv_dups == 5u);

    // restarting the scan forgets everything
    scan(false, 0, 1);
    CHECK(uart[4] == 0u && uart[5] == 1u);
    CHECK(legacy(0, 1, near, sizeof(near), -40) && legacy(0, 1, near, sizeof(near), -40)); // stopped: pass
    scan(false, 1, 1);
    CHECK(legacy(0, 1, near, sizeof(near), -40) && !legacy(0, 1, near, sizeof(near), -40));

    // extended scan
    scan(true, 1, 1);
    CHECK(uart_len == 10u && uart[4] == 1u && uart[5] == 0u);
    CHECK(extended(0x13, 1, 0xFF, near, sizeof(near), -40) && !extended(0x13, 1, 0xFF, near, sizeof(near), -60));
    CHECK(extended(0x13, 1, 0xFF, drop, sizeof(drop), -40) && extended(0x13, 1, 2, drop, sizeof(drop), -40));
    CHECK(extended(0x20, 1, 1, near, sizeof(near), -40) && extended(0x20, 1, 1, near, sizeof(near), -40)); // fragments
    uint8_t big[229];
    memset(big, 7, sizeof(big));
    CHECK(extended(0, 9, 1, big, sizeof(big), -40) && !extended(0, 9, 1, big, sizeof(big), -40));
    scan(true, 1, 2);
    CHECK(uart[5] == 2u); // per-period filtering stays with the controller
    CHECK(extended(0x13, 1, 0xFF, near, sizeof(near), -40) && extended(0x13, 1, 0xFF, near, sizeof(near), -40));

    // malformed or multi-report events and other LE events pass
    scan(false, 1, 1);
    const uint8_t two[] = {4, 0x3E, 22, 2, 2, 0, 1, 1, 2, 3, 4, 5, 6, 0, 0xD0, 0, 1, 2, 2, 3, 4, 5, 6, 0, 0xD0};
    const uint8_t lie[] = {4, 0x3E, 12, 2, 1, 0, 1, 1, 2, 3, 4, 5, 6, 200, 0xD0};
    const uint8_t tiny[] = {4, 0x3E, 1, 2}, other[] = {4, 0x3E, 4, 0x14, 1, 0, 0};
    for (int i = 0; i < 2; ++i) {
        unsigned b = hosts;
        x1e_bt_h4_feed_rx(&h4, two, sizeof(two));
        x1e_bt_h4_feed_rx(&h4, lie, sizeof(lie));
        x1e_bt_h4_feed_rx(&h4, tiny, sizeof(tiny));
        x1e_bt_h4_feed_rx(&h4, other, sizeof(other));
        CHECK(hosts == b + 4u);
    }

    // a crowded room: at worst an old report comes again, a new one is never held back
    for (unsigned r = 0; r < 20000u; ++r) {
        const uint8_t d[] = {5, 0xFF, (uint8_t)r, (uint8_t)(r >> 8), (uint8_t)(r >> 16), 9};
        CHECK(legacy(0, (uint8_t)(r % 200u), d, sizeof(d), -40));
        CHECK(!legacy(0, (uint8_t)(r % 200u), d, sizeof(d), -41));
    }

    // a coexistence restart keeps the controller's filter off
    const uint8_t params[] = {1, 0x0B, 0x20, 7, 0, 0x60, 0, 0x60, 0, 1, 0};
    scan(false, 0, 0);
    x1e_bt_h4_feed_tx(&h4, params, sizeof(params));
    complete(0x200Bu);
    scan(false, 1, 1);
    x1e_bt_h4_set_coex_2g(&h4, true);
    complete(0x200Cu);
    complete(0x200Bu);
    CHECK(uart[1] == 0x0Cu && uart[4] == 1u && uart[5] == 0u);
    complete(0x200Cu);
    CHECK(legacy(0, 1, near, sizeof(near), -40) && !legacy(0, 1, near, sizeof(near), -40));

    printf("advdup: %d checks ok\n", g_checks);
    return 0;
}
