// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host test for the multi-advertising emulation in X1EBtH4 against a controller model with one legacy advertiser.
// cc -std=gnu11 -fsanitize=address,undefined -I. test_bt_h4_madv.c X1EBtH4.c -o t && ./t

#include "X1EBtH4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static struct x1e_bt_h4 h4;
static struct {
    uint64_t now;
    // controller
    bool on, scan, have_addr, mute, need_slow;
    uint8_t fail_on; // status for the next enable
    uint8_t params[15], data[32], air[32], air_type;
    uint16_t air_int;
    uint32_t starts, cmds, vsc_seen;
    uint8_t q[64][300]; size_t qlen[64]; unsigned qh, qt;
    // host
    uint8_t cc[300]; size_t cc_len; unsigned ccs;
} m;

static uint64_t now_ms(void *c) { (void)c; return m.now; }

static int to_uart(void *c, const uint8_t *d, size_t n)
{
    (void)c;
    if (d[0] == 1u) {
        CHECK(m.qt - m.qh < 1u); // single command credit
        memcpy(m.q[m.qt % 64u], d, n);
        m.qlen[m.qt++ % 64u] = n;
    }
    return 0;
}

static int to_host(void *c, const uint8_t *d, size_t n)
{
    (void)c;
    if (d[1] == 0x0Eu) {
        memcpy(m.cc, d, n);
        m.cc_len = n;
        m.ccs++;
    }
    return 0;
}

static void controller(void)
{
    while (!m.mute && m.qh != m.qt) {
        const uint8_t *f = m.q[m.qh++ % 64u];
        const uint16_t op = (uint16_t)(f[1] | (f[2] << 8));
        uint8_t st = 0u;
        m.cmds++;
        if ((op >> 10) == 0x3Fu) m.vsc_seen++;
        if (op == 0x2005u) { if (m.on || m.scan) st = 0x0Cu; else m.have_addr = true; }
        if (op == 0x2006u) {
            const unsigned lo = f[4] | (f[5] << 8), hi = f[6] | (f[7] << 8);
            if (m.on) st = 0x0Cu;
            else if (lo < 0x20u || hi > 0x4000u || lo > hi || f[8] > 4u || !(f[17] & 7u)) st = 0x12u;
            else if (m.need_slow && f[8] >= 2u && lo < 0xA0u) st = 0x12u;
            else if (f[9] == 1u && !m.have_addr) st = 0x12u;
            else memcpy(m.params, f + 4, 15);
        }
        if (op == 0x2008u) memcpy(m.data, f + 4, 32);
        if (op == 0x200Cu) m.scan = f[4];
        if (op == 0x200Au) {
            if (f[4] && m.fail_on) { st = m.fail_on; m.fail_on = 0u; }
            else {
                if (f[4] && !m.on) { m.starts++; memcpy(m.air, m.data, 32); m.air_type = m.params[4];
                                     m.air_int = (uint16_t)(m.params[2] | (m.params[3] << 8)); }
                m.on = f[4];
            }
        }
        const uint8_t cc[7] = {4u, 0x0Eu, 4u, 1u, f[1], f[2], st};
        x1e_bt_h4_feed_rx(&h4, cc, sizeof(cc));
    }
}

static uint8_t host(uint16_t op, const uint8_t *p, uint8_t n)
{
    uint8_t f[260] = {1u, (uint8_t)op, (uint8_t)(op >> 8), n};
    if (n) memcpy(f + 4, p, n);
    const unsigned before = m.ccs;
    x1e_bt_h4_feed_tx(&h4, f, 4u + n);
    controller();
    CHECK(m.ccs == before + 1u && m.cc[4] == (uint8_t)op && m.cc[5] == (uint8_t)(op >> 8));
    return m.cc[6];
}

static void run(unsigned ms)
{
    for (unsigned i = 0u; i < ms; i += 50u) { m.now += 50u; (void)x1e_bt_h4_poll(&h4); controller(); }
}

static void init(void)
{
    memset(&m, 0, sizeof(m));
    m.now = 5000u;
    const struct x1e_bt_h4_ops ops = {.emit_to_uart = to_uart, .emit_to_host = to_host, .now_ms = now_ms};
    x1e_bt_h4_init(&h4, &ops, true, true, false);
}

static uint8_t create(uint8_t type)
{
    const uint8_t p[7] = {type, 1u, 2u, 3u, 4u, 5u, 0xC6u};
    CHECK(host(0xFD48u, p, 7u) == 0u && m.cc_len == 8u && m.cc[2] == 5u);
    return m.cc[7];
}
static uint8_t params(uint8_t id, uint16_t iv, uint8_t type)
{
    const uint8_t p[8] = {id, (uint8_t)iv, (uint8_t)(iv >> 8), (uint8_t)iv, (uint8_t)(iv >> 8), type, 7u, 0u};
    return host(0xFD4Au, p, 8u);
}
static uint8_t data(uint8_t id, uint8_t tag)
{
    uint8_t p[33] = {id, 24u, 0x17u, 0xFFu, 0x4Cu, 0x00u, tag};
    return host(0xFD4Bu, p, 33u);
}
static uint8_t enable(uint8_t id, uint8_t on)
{
    const uint8_t p[7] = {id, on};
    return host(0xFD4Du, p, 7u);
}

int main(void)
{
    // One instance: exactly what the host asked for goes on air, and stays there.
    init();
    const uint8_t a = create(1u), b = create(1u), c = create(0u);
    CHECK(a == 1u && b == 2u && c == 3u && !m.on && m.cmds == 0u);
    CHECK(params(b, 0x30u, 3u) == 0u && data(b, 5u) == 0u && !m.on);
    CHECK(enable(b, 1u) == 0u && m.on && m.air[0] == 24u && m.air[5] == 5u && m.air_type == 3u && m.air_int == 0x30u);
    CHECK(m.have_addr && m.vsc_seen == 0u);
    run(3000u);
    CHECK(m.on && m.starts == 1u);
    // New data while on air is picked up, the same data again is not a restart.
    CHECK(data(b, 6u) == 0u && m.on && m.air[5] == 6u && m.starts == 2u);
    CHECK(data(b, 6u) == 0u && m.starts == 2u);

    // Two instances take turns; both intervals fit into a dwell.
    CHECK(params(a, 0x122u, 0u) == 0u && data(a, 9u) == 0u && enable(a, 1u) == 0u);
    unsigned seen_a = 0u, seen_b = 0u;
    for (unsigned i = 0u; i < 40u; i++) {
        run(50u);
        CHECK(m.on && m.air_int <= 0x60u);
        if (m.air[5] == 9u) { seen_a++; CHECK(m.air_type == 0u); } else { seen_b++; CHECK(m.air[5] == 6u && m.air_type == 3u); }
    }
    CHECK(seen_a >= 12u && seen_b >= 12u);

    // Host commands during a rotation are answered once and in order.
    const uint8_t scan_on[2] = {1u, 0u};
    for (unsigned i = 0u; i < 30u; i++) { m.now += 70u; m.mute = true; (void)x1e_bt_h4_poll(&h4); m.mute = false; CHECK(host(0x200Cu, scan_on, 2u) == 0u); }
    CHECK(m.scan);
    CHECK(enable(a, 0u) == 0u);
    run(500u);
    CHECK(m.on && m.air[5] == 6u && m.air_int == 0x30u);
    CHECK(enable(b, 0u) == 0u && !m.on);
    const uint32_t cmds = m.cmds;
    run(2000u);
    CHECK(m.cmds == cmds);

    // Errors: bad handles and lengths are refused, a rejected enable is retried, a mute controller does not wedge.
    CHECK(enable(7u, 1u) == 0x12u && enable(0u, 1u) == 0x12u && params(b, 0x30u, 9u) == 0x12u);
    const uint8_t shorty[1] = {b};
    CHECK(host(0xFD4Bu, shorty, 1u) == 0x12u);
    m.fail_on = 0x0Cu;
    CHECK(enable(b, 1u) == 0u && !m.on && h4.stats.madv_errors == 1u && h4.stats.madv_last_error == 0x0Cu);
    run(1200u);
    CHECK(m.on && m.air[5] == 6u);
    m.mute = true;
    uint8_t p[33] = {b, 24u, 0u, 0u, 0u, 0u, 8u}, f[37] = {1u, 0x4Bu, 0xFDu, 33u};
    memcpy(f + 4, p, 33u);
    x1e_bt_h4_feed_tx(&h4, f, sizeof(f));
    m.now += 600u; m.qh = m.qt; // lost
    m.mute = false;
    (void)x1e_bt_h4_poll(&h4);
    run(1500u);
    CHECK(m.on && m.air[5] == 8u && h4.stats.madv_errors == 2u);

    // A central connects: the controller has stopped, only the host starts it again.
    const uint8_t conn[22] = {4u, 0x3Eu, 19u, 1u, 0u, 0x40u, 0u, 1u};
    m.on = false;
    x1e_bt_h4_feed_rx(&h4, conn, sizeof(conn));
    run(1000u);
    CHECK(!m.on);
    CHECK(enable(b, 1u) == 0u && m.on);
    // ... but not when we are the central.
    uint8_t central[22]; memcpy(central, conn, sizeof(conn)); central[7] = 0u;
    x1e_bt_h4_feed_rx(&h4, central, sizeof(central));
    CHECK(h4.madv_on_air);

    // Removal, table limit, reset, old non-connectable interval limit, off switch.
    const uint8_t rm[1] = {b};
    CHECK(host(0xFD49u, rm, 1u) == 0u && !m.on && enable(b, 1u) == 0x12u);
    for (unsigned i = 0u; i < 6u; i++) (void)create(1u);
    const uint8_t cp[7] = {1u};
    CHECK(host(0xFD48u, cp, 7u) == 0x07u && m.cc_len == 7u);
    init();
    m.need_slow = true;
    CHECK(create(1u) == 1u && params(1u, 0x30u, 3u) == 0u && data(1u, 1u) == 0u && enable(1u, 1u) == 0u);
    CHECK(m.on && m.air_int == 0xA0u && h4.madv_slow_nonconn);
    m.on = false;
    CHECK(host(0x0C03u, NULL, 0u) == 0u);
    run(1000u);
    CHECK(!m.on && create(1u) == 1u);
    init();
    x1e_bt_h4_set_madv_enabled(&h4, false);
    CHECK(host(0xFD48u, cp, 7u) == 0x01u && x1e_bt_h4_poll(&h4) == 0u);
    printf("PASS: test_bt_h4_madv (%d checks)\n", g_checks);
    return 0;
}
