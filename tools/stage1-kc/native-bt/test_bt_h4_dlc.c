// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host test: bluetoothd gets a Data Length Change for every LE peer that advertises Data Packet Length Extension.
// Build and run from the repository root:
//   clang -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -Itools/stage1-kc/native-bt \
//     tools/stage1-kc/native-bt/test_bt_h4_dlc.c tools/stage1-kc/native-bt/X1EBtH4.c -o /tmp/test_bt_h4_dlc && /tmp/test_bt_h4_dlc
//
// The sequences follow HCI logs of a WCN7850 with two LE HID peers; addresses are replaced.

#include "X1EBtH4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct host_log { size_t count; size_t lens[64]; uint8_t data[64][300]; };

static int g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static int emit_host(void *ctx, const uint8_t *d, size_t len)
{
    struct host_log *l = ctx;
    CHECK(l->count < 64 && len <= sizeof(l->data[0]));
    memcpy(l->data[l->count], d, len);
    l->lens[l->count++] = len;
    return 0;
}

static void start(struct x1e_bt_h4 *h4, struct host_log *l, bool patch)
{
    const struct x1e_bt_h4_ops ops = { .ctx = l, .emit_to_host = emit_host };
    memset(l, 0, sizeof(*l));
    x1e_bt_h4_init(h4, &ops, patch, true, false);
}

static void connected(struct x1e_bt_h4 *h4, uint8_t handle)
{
    uint8_t ev[34] = { 0x04, 0x3e, 31, 0x0a, 0x00, handle, 0x00, 0x00, 0x01 };
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

static void features(struct x1e_bt_h4 *h4, uint8_t status, uint8_t handle, uint8_t f0, uint8_t f1)
{
    const uint8_t ev[15] = { 0x04, 0x3e, 12, 0x04, status, handle, 0x00, f0, f1 };
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

static void data_length(struct x1e_bt_h4 *h4, uint8_t handle)
{
    const uint8_t ev[14] = { 0x04, 0x3e, 11, 0x07, handle, 0x00, 0x1b, 0, 0x48, 8, 0x1b, 0, 0x48, 8 };
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

static void disconnected(struct x1e_bt_h4 *h4, uint8_t handle)
{
    const uint8_t ev[7] = { 0x04, 0x05, 4, 0x00, handle, 0x00, 0x16 };
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

static size_t reports(const struct host_log *l, uint8_t handle)
{
    size_t n = 0;
    for (size_t i = 0; i < l->count; i++)
        n += l->lens[i] == 14 && l->data[i][1] == 0x3e && l->data[i][3] == 0x07 && l->data[i][4] == handle;
    return n;
}

int main(void)
{
    static struct x1e_bt_h4 h4;
    static struct host_log l;

    // Mouse: the controller reports a change before the features. Nothing is added.
    start(&h4, &l, true);
    connected(&h4, 1); data_length(&h4, 1); features(&h4, 0, 1, 0x25, 0x49);
    CHECK(reports(&l, 1) == 1 && l.count == 3);

    // Keyboard: Data Packet Length Extension, no 2M PHY, no change from the controller.
    connected(&h4, 3); features(&h4, 0, 3, 0x3d, 0x00);
    CHECK(reports(&l, 3) == 1);
    static const uint8_t want[14] = { 0x04, 0x3e, 11, 0x07, 3, 0, 0x1b, 0, 0x48, 1, 0x1b, 0, 0x48, 1 };
    CHECK(l.data[l.count - 2][3] == 0x04);              // after the features, never before
    CHECK(memcmp(l.data[l.count - 1], want, sizeof(want)) == 0);

    // A real report that comes later still passes, and a reused handle starts afresh.
    data_length(&h4, 3);
    CHECK(reports(&l, 3) == 2);
    disconnected(&h4, 3); connected(&h4, 3); features(&h4, 0, 3, 0x3d, 0x00);
    CHECK(reports(&l, 3) == 3);
    data_length(&h4, 3); connected(&h4, 3); features(&h4, 0, 3, 0x3d, 0x00);   // disconnection event lost
    CHECK(reports(&l, 3) == 5);

    // Not wanted: a peer without the feature, a failed read, or the patch turned off.
    connected(&h4, 5); features(&h4, 0, 5, 0x1d, 0x00); features(&h4, 0x3e, 5, 0x3d, 0x00);
    CHECK(reports(&l, 5) == 0);
    start(&h4, &l, false);
    connected(&h4, 3); features(&h4, 0, 3, 0x3d, 0x00);
    CHECK(reports(&l, 3) == 0 && l.count == 2);

    // More links than slots: never follow an untracked real report with the defaults.
    start(&h4, &l, true);
    for (uint8_t h = 1; h <= 20; h++) { connected(&h4, h); data_length(&h4, h); }
    for (uint8_t h = 1; h <= 20; h++) { features(&h4, 0, h, 0x3d, 0x00); CHECK(reports(&l, h) == 1); }

    // Byte-at-a-time input gives the same result.
    start(&h4, &l, true);
    const uint8_t ev[15] = { 0x04, 0x3e, 12, 0x04, 0, 3, 0, 0x3d };
    for (size_t i = 0; i < sizeof(ev); i++) x1e_bt_h4_feed_rx(&h4, ev + i, 1);
    CHECK(reports(&l, 3) == 1);

    printf("PASS: test_bt_h4_dlc (%d checks)\n", g_checks);
    return 0;
}
