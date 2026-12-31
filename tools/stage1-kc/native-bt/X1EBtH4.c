// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EBtH4: Clean-room HCI H4 streaming packetizer, IBS stripper, and macOS bluetoothd adapter.

#include "X1EBtH4.h"
#include <stdarg.h>
#include <string.h>

#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#define H4_PKT_CMD       0x01u
#define H4_PKT_ACL       0x02u
#define H4_PKT_SCO       0x03u
#define H4_PKT_EVT       0x04u
#define H4_PKT_ISO       0x05u

#define H4_IBS_WAKE_ACK  0xFCu
#define H4_IBS_WAKE_IND  0xFDu
#define H4_IBS_SLEEP_IND 0xFEu

#define HCI_OP_RESET                     0x0C03u
#define HCI_OP_WRITE_DEF_ERR_DATA_REPORT 0x0C5Bu
#define HCI_OP_READ_LOCAL_SUPP_CMDS      0x1002u
#define HCI_OP_LE_SET_EVENT_MASK         0x2001u
#define HCI_OP_LE_SET_RANDOM_ADDR        0x2005u
#define HCI_OP_LE_SET_ADV_PARAMS         0x2006u
#define HCI_OP_LE_SET_ADV_DATA           0x2008u
#define HCI_OP_LE_SET_SCAN_RSP           0x2009u
#define HCI_OP_LE_SET_ADV_ENABLE         0x200Au
#define HCI_OP_LE_SET_SCAN_PARAMS        0x200Bu
#define HCI_OP_LE_SET_SCAN_ENABLE        0x200Cu
#define HCI_OP_LE_CREATE_CONN            0x200Du
#define HCI_OP_LE_SET_EXT_SCAN_PARAMS    0x2041u
#define HCI_OP_LE_SET_EXT_SCAN_ENABLE    0x2042u
#define QCA_OP_EDL_PATCH                 0xFC00u
// Multi-advertising vendor commands bluetoothd uses on this chipset family; the last three octets of the
// parameters are taken in the order of HCI LE Set Advertising Parameters (type, channel map, filter policy).
#define BCM_OP_CREATE_MULTI_ADV_INST     0xFD48u // addr type, addr[6] -> status, instance
#define BCM_OP_REMOVE_MULTI_ADV_INST     0xFD49u // instance
#define BCM_OP_SET_MULTI_ADV_PARAMS      0xFD4Au // instance, int min[2], int max[2], type, channel map, filter
#define BCM_OP_SET_MULTI_ADV_DATA        0xFD4Bu // instance, len, data[31]
#define BCM_OP_SET_MULTI_ADV_ENABLE      0xFD4Du // instance, enable, duration[4], flag
#define BCM_OP_SET_MULTI_ADV_ADDR        0xFD4Eu // instance, addr type, addr[6]

#define MADV_DWELL_MS        200u  // time on air per instance while several are enabled
#define MADV_STEP_TIMEOUT_MS 500u
#define MADV_RETRY_MS        1000u
#define MADV_INT_MIN         0x0020u // 20 ms, lower limit of the specification
#define MADV_INT_ROTATE_MAX  0x0060u // 60 ms, so that every dwell carries a few events
#define MADV_INT_SLOW        0x00A0u // 100 ms, non-connectable limit before Bluetooth 5.0

enum {
    MADV_IDLE = 0u,
    MADV_WAIT_OFF,
    MADV_WAIT_ADDR,
    MADV_WAIT_PARAMS,
    MADV_WAIT_DATA,
    MADV_WAIT_RSP,
    MADV_WAIT_ON,
};

// Bluetooth Core Spec v5.4 Vol 4 Part E §7.8.10/§7.8.64:
// 1 tick = 0.625 ms. Under 2.4 GHz Wi-Fi/AWDL coexistence, clamp LE scan window
// to <= 16 ticks (10.0 ms) and enforce passive <= 10% / active <= 20% duty cycle.
#define X1E_BT_COEX_MIN_TICKS            0x0004u
#define X1E_BT_COEX_MAX_WINDOW_TICKS     16u
#define X1E_BT_COEX_LEGACY_MAX_TICKS     0x4000u
#define X1E_BT_COEX_EXT_MAX_TICKS        0xFFFFu

enum {
    COEX_FSM_IDLE            = 0u,
    COEX_FSM_WAIT_DISABLE_CC = 1u,
    COEX_FSM_WAIT_PARAMS_CC  = 2u,
    COEX_FSM_WAIT_ENABLE_CC  = 3u,
};

static inline uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void h4_trace(struct x1e_bt_h4 *h4, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void h4_trace(struct x1e_bt_h4 *h4, const char *fmt, ...)
{
    if (!h4 || !h4->trace_enabled || !h4->ops.trace)
        return;
    char line[256];
    uint64_t ms = h4->ops.now_ms ? h4->ops.now_ms(h4->ops.ctx) : 0ULL;
    int hdr = snprintf(line, sizeof(line), "%llu.%03llu ",
                       (unsigned long long)(ms / 1000ULL),
                       (unsigned long long)(ms % 1000ULL));
    if (hdr < 0 || (size_t)hdr >= sizeof(line))
        return;
    va_list ap;
    va_start(ap, fmt);
    int body = vsnprintf(line + hdr, sizeof(line) - (size_t)hdr, fmt, ap);
    va_end(ap);
    if (body < 0)
        return;
    size_t total = (size_t)hdr + (size_t)body;
    if (total >= sizeof(line))
        total = sizeof(line) - 1u;
    h4->ops.trace(h4->ops.ctx, line, total);
}

static void format_hex(const uint8_t *data, size_t len, size_t max_bytes, char *out, size_t out_sz)
{
    size_t pos = 0;
    size_t n = len < max_bytes ? len : max_bytes;
    for (size_t i = 0; i < n && pos + 4 <= out_sz; i++) {
        int w = snprintf(out + pos, out_sz - pos, i ? " %02x" : "%02x", data[i]);
        if (w > 0)
            pos += (size_t)w;
    }
    if (len > n && pos + 4 <= out_sz) {
        int w = snprintf(out + pos, out_sz - pos, "...");
        if (w > 0)
            pos += (size_t)w;
    }
    if (out_sz)
        out[pos < out_sz ? pos : out_sz - 1u] = '\0';
}

static size_t h4_header_size(uint8_t pkt_type)
{
    switch (pkt_type) {
    case H4_PKT_CMD: return 4u;
    case H4_PKT_ACL: return 5u;
    case H4_PKT_SCO: return 4u;
    case H4_PKT_EVT: return 3u;
    case H4_PKT_ISO: return 5u;
    default:         return 0u;
    }
}

static size_t h4_total_length(const uint8_t *buf)
{
    switch (buf[0]) {
    case H4_PKT_CMD: return 4u + buf[3];
    case H4_PKT_ACL: return 5u + get_le16(buf + 3);
    case H4_PKT_SCO: return 4u + buf[3];
    case H4_PKT_EVT: return 3u + buf[2];
    case H4_PKT_ISO: return 5u + (get_le16(buf + 3) & 0x3FFFu);
    default:         return 0u;
    }
}

static void emit_synthetic_cc_payload(struct x1e_bt_h4 *h4, uint16_t opcode, uint8_t status,
                                      const uint8_t *payload, size_t payload_len)
{
    if (!h4->ops.emit_to_host)
        return;
    if (payload_len > X1E_BT_H4_VSC_PAYLOAD_MAX)
        payload_len = X1E_BT_H4_VSC_PAYLOAD_MAX;
    uint8_t cc[7u + X1E_BT_H4_VSC_PAYLOAD_MAX];
    cc[0] = H4_PKT_EVT;
    cc[1] = 0x0Eu; // Command Complete
    cc[2] = (uint8_t)(4u + payload_len);
    cc[3] = 0x01u; // Num HCI Command Packets
    cc[4] = (uint8_t)(opcode & 0xFFu);
    cc[5] = (uint8_t)(opcode >> 8);
    cc[6] = status;
    if (payload_len > 0u && payload)
        memcpy(cc + 7u, payload, payload_len);
    (void)h4->ops.emit_to_host(h4->ops.ctx, cc, 7u + payload_len);
}

static void emit_synthetic_cc(struct x1e_bt_h4 *h4, uint16_t opcode, uint8_t status)
{
    emit_synthetic_cc_payload(h4, opcode, status, NULL, 0u);
}

// LE Data Length Change tracking. bluetoothd holds back "link ready", and with it GATT and pairing, until it gets
// this event for every peer whose features include Data Packet Length Extension. The controller only sends the event
// when a value changes (Bluetooth Core Spec v5.4 Vol 4 Part E 7.7.65.7), so a peer that stays at the defaults is
// dropped after 30 s without a pairing attempt.
#define HCI_EVT_DISCONNECTION_COMPLETE   0x05u
#define HCI_EVT_LE_META                  0x3Eu
#define LE_SUB_CONNECTION_COMPLETE       0x01u
#define LE_SUB_READ_REMOTE_FEATURES      0x04u
#define LE_SUB_DATA_LENGTH_CHANGE        0x07u
#define LE_SUB_ENH_CONNECTION_COMPLETE   0x0Au
#define LE_SUB_ENH_CONNECTION_COMPLETE2  0x29u
#define LE_FEATURE0_DATA_LENGTH_EXT      0x20u

static uint16_t *le_dlc_slot(struct x1e_bt_h4 *h4, uint16_t key)
{
    for (size_t i = 0; i < X1E_BT_H4_LE_LINKS_MAX; i++) {
        if (h4->le_dlc_seen[i] == key)
            return &h4->le_dlc_seen[i];
    }
    return NULL;
}

static void le_dlc_forget(struct x1e_bt_h4 *h4, uint16_t handle)
{
    uint16_t *slot = le_dlc_slot(h4, (uint16_t)(handle + 1u));
    if (slot)
        *slot = 0u;
}

// Returns true when the event just forwarded must be followed by a Data Length Change with the current (default) values.
static bool le_dlc_track_event(struct x1e_bt_h4 *h4, const uint8_t *frame, uint16_t *handle)
{
    const uint8_t evt = frame[1];
    const uint8_t plen = frame[2];
    if (evt == HCI_EVT_DISCONNECTION_COMPLETE && plen >= 4u) {
        if (frame[3] == 0u)
            le_dlc_forget(h4, get_le16(frame + 4) & 0x0FFFu);
        return false;
    }
    if (evt != HCI_EVT_LE_META || plen < 4u)
        return false;
    const uint8_t sub = frame[3];
    if (sub == LE_SUB_CONNECTION_COMPLETE || sub == LE_SUB_ENH_CONNECTION_COMPLETE ||
        sub == LE_SUB_ENH_CONNECTION_COMPLETE2) {
        if (frame[4] == 0u)
            le_dlc_forget(h4, get_le16(frame + 5) & 0x0FFFu);
    } else if (sub == LE_SUB_DATA_LENGTH_CHANGE && plen >= 11u) {
        const uint16_t key = (uint16_t)((get_le16(frame + 4) & 0x0FFFu) + 1u);
        if (!le_dlc_slot(h4, key)) {
            uint16_t *slot = le_dlc_slot(h4, 0u);
            if (slot)
                *slot = key;
        }
    } else if (sub == LE_SUB_READ_REMOTE_FEATURES && plen >= 12u && frame[4] == 0u &&
               (frame[7] & LE_FEATURE0_DATA_LENGTH_EXT) != 0u) {
        *handle = get_le16(frame + 5) & 0x0FFFu;
        // With no free slot an earlier report may have gone unrecorded; stay silent rather than contradict it.
        return !le_dlc_slot(h4, (uint16_t)(*handle + 1u)) && le_dlc_slot(h4, 0u);
    }
    return false;
}

static void emit_default_data_length(struct x1e_bt_h4 *h4, uint16_t handle)
{
    // 27 octets / 328 us both ways: the values every LE link starts with, still in force on this one.
    const uint8_t ev[14] = {
        H4_PKT_EVT, HCI_EVT_LE_META, 11u, LE_SUB_DATA_LENGTH_CHANGE,
        (uint8_t)(handle & 0xFFu), (uint8_t)(handle >> 8),
        0x1Bu, 0x00u, 0x48u, 0x01u, 0x1Bu, 0x00u, 0x48u, 0x01u
    };
    h4->stats.le_dlc_injected++;
    h4_trace(h4, "RX EVT 0x3e sub=0x07 INJECT handle=0x%04x 27/328 (controller kept the defaults)\n", handle);
    if (h4->ops.emit_to_host)
        (void)h4->ops.emit_to_host(h4->ops.ctx, ev, sizeof(ev));
}

static inline void h4_lock_rules(struct x1e_bt_h4 *h4)
{
    if (h4 && h4->ops.lock_rules)
        h4->ops.lock_rules(h4->ops.ctx);
}

static inline void h4_unlock_rules(struct x1e_bt_h4 *h4)
{
    if (h4 && h4->ops.unlock_rules)
        h4->ops.unlock_rules(h4->ops.ctx);
}

static void clear_vsc_rules_locked(struct x1e_bt_h4 *h4)
{
    memset(h4->vsc_rules, 0, sizeof(h4->vsc_rules));
}

static int set_vsc_rule_locked(struct x1e_bt_h4 *h4, uint16_t opcode, uint8_t action,
                               uint8_t status, const uint8_t *payload, size_t payload_len)
{
    if (!h4 || opcode == QCA_OP_EDL_PATCH || payload_len > X1E_BT_H4_VSC_PAYLOAD_MAX)
        return -1;
    if (action != X1E_BT_VSC_ACT_SYNTH && action != X1E_BT_VSC_ACT_PASS)
        return -1;

    int free_idx = -1;
    for (size_t i = 0; i < X1E_BT_H4_VSC_RULES_MAX; i++) {
        if (h4->vsc_rules[i].used && h4->vsc_rules[i].opcode == opcode) {
            free_idx = (int)i;
            break;
        }
        if (!h4->vsc_rules[i].used && free_idx < 0)
            free_idx = (int)i;
    }
    if (free_idx < 0)
        return -1;

    struct x1e_bt_h4_vsc_rule *r = &h4->vsc_rules[free_idx];
    memset(r, 0, sizeof(*r));
    r->used = true;
    r->opcode = opcode;
    r->action = action;
    r->status = status;
    r->payload_len = (uint8_t)payload_len;
    if (payload_len > 0u && payload)
        memcpy(r->payload, payload, payload_len);
    return 0;
}

static void load_default_vsc_rules_locked(struct x1e_bt_h4 *h4)
{
    clear_vsc_rules_locked(h4);
    h4->vsc_default_action = X1E_BT_VSC_ACT_SYNTH;
    // Unknown vendor-specific commands return status=0x01 (Unknown HCI Command) so Apple's
    // Broadcom parsers skip payload reads cleanly and fall back to standard HCI commands.
    h4->vsc_default_status = 0x01u;
    // BCM VSC Read Verbose Config Version Info (0xFC79): chip_id=0x49 -> BCM_20702B0 (chipset=3),
    // target_id=0x00, build_base=0x0001 (LE), build_num=0x0001 (LE).
    static const uint8_t kFc79Payload[6] = {0x49u, 0x00u, 0x01u, 0x00u, 0x01u, 0x00u};
    (void)set_vsc_rule_locked(h4, 0xFC79u, X1E_BT_VSC_ACT_SYNTH, 0x00u, kFc79Payload, sizeof(kFc79Payload));
    // WCN7850 does not advertise Write Default Erroneous Data Reporting (0x0C5B) in 0x1002[18]:3;
    // return synthetic Command Complete (status=0x00) to avoid bluetoothd aborting HCI init (reason=108).
    (void)set_vsc_rule_locked(h4, HCI_OP_WRITE_DEF_ERR_DATA_REPORT, X1E_BT_VSC_ACT_SYNTH, 0x00u, NULL, 0u);
}

static void send_frame_to_uart(struct x1e_bt_h4 *h4, const uint8_t *frame, size_t len)
{
    if (!h4 || !h4->ops.emit_to_uart || !frame || !len)
        return;
    if (h4->peer_asleep) {
        const uint8_t wake_ind = H4_IBS_WAKE_IND;
        (void)h4->ops.emit_to_uart(h4->ops.ctx, &wake_ind, 1u);
        h4->stats.ibs_wake_ind_tx++;
        h4->peer_asleep = false;
    }
    (void)h4->ops.emit_to_uart(h4->ops.ctx, frame, len);
}

static bool cmd_requires_random_addr(uint16_t opcode, uint8_t plen, const uint8_t *frame)
{
    if (opcode == HCI_OP_LE_SET_SCAN_PARAMS && plen == 7u && frame[9] == 0x01u)
        return true;
    if (opcode == HCI_OP_LE_SET_ADV_PARAMS && plen == 15u && frame[9] == 0x01u)
        return true;
    if (opcode == HCI_OP_LE_CREATE_CONN && plen == 25u && frame[16] == 0x01u)
        return true;
    if (opcode == HCI_OP_LE_SET_EXT_SCAN_PARAMS && plen >= 3u && frame[4] == 0x01u)
        return true;
    return false;
}

static bool should_trace_data_frame(const struct x1e_bt_h4 *h4, uint64_t count)
{
    return h4->trace_data || count == 1u || (count & 0xFFu) == 0u;
}

static uint8_t popcount_u8(uint8_t v)
{
    uint8_t c = 0u;
    while (v) {
        c += (uint8_t)(v & 1u);
        v >>= 1;
    }
    return c;
}

static bool coex_clamp_timings(uint8_t scan_type, uint16_t *interval, uint16_t *window, uint16_t max_ticks)
{
    const uint16_t orig_int = *interval;
    const uint16_t orig_win = *window;
    uint16_t win = orig_win;
    uint16_t itv = orig_int;

    if (win > X1E_BT_COEX_MAX_WINDOW_TICKS)
        win = X1E_BT_COEX_MAX_WINDOW_TICKS;
    if (win < X1E_BT_COEX_MIN_TICKS)
        win = X1E_BT_COEX_MIN_TICKS;

    const uint32_t mult = (scan_type == 0x00u) ? 10u : 5u; // passive <= 10%, active <= 20%
    uint32_t min_itv = (uint32_t)win * mult;
    if (min_itv > (uint32_t)max_ticks)
        min_itv = (uint32_t)max_ticks;
    if (itv < (uint16_t)min_itv)
        itv = (uint16_t)min_itv;
    if (win > itv)
        win = itv;

    *interval = itv;
    *window = win;
    return (itv != orig_int) || (win != orig_win);
}

static bool coex_apply_legacy_scan_cmd(struct x1e_bt_h4 *h4, uint8_t *frame, bool clamp, bool record_stats)
{
    const uint8_t scan_type = frame[4];
    uint16_t itv = get_le16(frame + 5u);
    uint16_t win = get_le16(frame + 7u);
    if (record_stats) {
        h4->stats.last_scan_int_raw = itv;
        h4->stats.last_scan_win_raw = win;
    }
    bool changed = false;
    if (clamp) {
        changed = coex_clamp_timings(scan_type, &itv, &win, X1E_BT_COEX_LEGACY_MAX_TICKS);
        if (changed) {
            put_le16(frame + 5u, itv);
            put_le16(frame + 7u, win);
            h4->stats.coex_scan_clamped++;
        }
    }
    if (record_stats) {
        h4->stats.last_scan_int_eff = itv;
        h4->stats.last_scan_win_eff = win;
    }
    return changed;
}

static bool coex_apply_ext_scan_cmd(struct x1e_bt_h4 *h4, uint8_t *frame, size_t len, bool clamp, bool record_stats)
{
    if (len < 7u)
        return false;
    const uint8_t plen = frame[3];
    const uint8_t n_phys = popcount_u8(frame[6]);
    if (n_phys == 0u || (size_t)plen != 3u + (size_t)n_phys * 5u || len != 4u + (size_t)plen)
        return false;

    bool any_changed = false;
    for (uint8_t i = 0u; i < n_phys; i++) {
        uint8_t *ent = frame + 7u + (size_t)i * 5u;
        const uint8_t scan_type = ent[0];
        uint16_t itv = get_le16(ent + 1u);
        uint16_t win = get_le16(ent + 3u);
        if (record_stats && i == 0u) {
            h4->stats.last_scan_int_raw = itv;
            h4->stats.last_scan_win_raw = win;
        }
        if (clamp && coex_clamp_timings(scan_type, &itv, &win, X1E_BT_COEX_EXT_MAX_TICKS)) {
            put_le16(ent + 1u, itv);
            put_le16(ent + 3u, win);
            any_changed = true;
        }
        if (record_stats && i == 0u) {
            h4->stats.last_scan_int_eff = itv;
            h4->stats.last_scan_win_eff = win;
        }
    }
    if (any_changed)
        h4->stats.coex_scan_clamped++;
    return any_changed;
}

static void coex_try_start_reconfig(struct x1e_bt_h4 *h4)
{
    if (!h4 || !h4->coex_reconfig_pending || !h4->coex_enabled)
        return;
    if (h4->coex_fsm != COEX_FSM_IDLE || h4->madv_step != MADV_IDLE || h4->host_cmd_inflight || h4->suppress_next_2005_cc)
        return;
    if (!h4->scan_active) {
        h4->coex_reconfig_pending = false;
        return;
    }
    if (h4->scan_is_ext) {
        if (!h4->have_ext_scan_cmd) {
            h4->coex_reconfig_pending = false;
            return;
        }
        static const uint8_t kExtDis[10] = {H4_PKT_CMD, 0x42u, 0x20u, 0x06u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        h4->coex_reconfig_pending = false;
        h4->coex_fsm = COEX_FSM_WAIT_DISABLE_CC;
        h4->coex_wait_opcode = HCI_OP_LE_SET_EXT_SCAN_ENABLE;
        h4_trace(h4, "COEX RECONF step1: disable ext scan (coex_2g=%u)\n", h4->coex_2g_active ? 1u : 0u);
        send_frame_to_uart(h4, kExtDis, sizeof(kExtDis));
    } else {
        if (!h4->have_legacy_scan_cmd) {
            h4->coex_reconfig_pending = false;
            return;
        }
        static const uint8_t kLegDis[6] = {H4_PKT_CMD, 0x0Cu, 0x20u, 0x02u, 0x00u, 0x00u};
        h4->coex_reconfig_pending = false;
        h4->coex_fsm = COEX_FSM_WAIT_DISABLE_CC;
        h4->coex_wait_opcode = HCI_OP_LE_SET_SCAN_ENABLE;
        h4_trace(h4, "COEX RECONF step1: disable legacy scan (coex_2g=%u)\n", h4->coex_2g_active ? 1u : 0u);
        send_frame_to_uart(h4, kLegDis, sizeof(kLegDis));
    }
}

static void handle_tx_frame(struct x1e_bt_h4 *h4, uint8_t *frame, size_t len);

static void coex_flush_held_host_cmd(struct x1e_bt_h4 *h4)
{
    if (h4->coex_hold_tx_len == 0u || h4->coex_hold_tx_len > sizeof(h4->coex_hold_tx_cmd))
        return;
    uint8_t local[sizeof(h4->coex_hold_tx_cmd)];
    const size_t n = h4->coex_hold_tx_len;
    memcpy(local, h4->coex_hold_tx_cmd, n);
    h4->coex_hold_tx_len = 0u;
    handle_tx_frame(h4, local, n);
}

// ---- Multi-advertising -------------------------------------------------------------------------------------------
// The WCN7850 takes the standard legacy advertising commands only, i.e. one advertiser, and the extended ones must
// not be mixed with the legacy scan commands the host uses. The enabled instances therefore take turns on air.

static uint64_t madv_now(const struct x1e_bt_h4 *h4)
{
    return h4->ops.now_ms ? h4->ops.now_ms(h4->ops.ctx) : 0u;
}

static void madv_reset(struct x1e_bt_h4 *h4)
{
    memset(h4->madv, 0, sizeof(h4->madv));
    h4->madv_cur = 0u;
    h4->madv_on_air = false;
    h4->madv_host_adv = false;
    h4->madv_step = MADV_IDLE;
    h4->madv_wait_opcode = 0u;
    h4->madv_retry_ms = 0u;
}

static uint32_t madv_count_enabled(const struct x1e_bt_h4 *h4)
{
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < X1E_BT_H4_MADV_MAX; i++)
        n += (h4->madv[i].used && h4->madv[i].enabled) ? 1u : 0u;
    return n;
}

static void madv_send(struct x1e_bt_h4 *h4, uint8_t step, uint16_t opcode, const uint8_t *param, uint8_t plen)
{
    uint8_t cmd[4u + 32u] = {H4_PKT_CMD, (uint8_t)(opcode & 0xFFu), (uint8_t)(opcode >> 8), plen};
    if (plen)
        memcpy(cmd + 4u, param, plen);
    h4->madv_step = step;
    h4->madv_wait_opcode = opcode;
    h4->madv_step_ms = madv_now(h4);
    send_frame_to_uart(h4, cmd, 4u + (size_t)plen);
}

static void madv_send_params(struct x1e_bt_h4 *h4)
{
    struct x1e_bt_h4_madv_inst *in = &h4->madv[h4->madv_cur];
    in->dirty = false; // a change from here on starts another round
    uint16_t lo = in->int_min;
    uint16_t hi = in->int_max;
    if (madv_count_enabled(h4) > 1u && hi > MADV_INT_ROTATE_MAX)
        hi = MADV_INT_ROTATE_MAX;
    if (hi < MADV_INT_MIN)
        hi = MADV_INT_MIN;
    if (h4->madv_slow_nonconn && in->adv_type >= 2u && hi < MADV_INT_SLOW)
        lo = hi = MADV_INT_SLOW;
    if (lo < MADV_INT_MIN)
        lo = MADV_INT_MIN;
    if (lo > hi)
        lo = hi;
    uint8_t p[15] = {0};
    put_le16(p, lo);
    put_le16(p + 2u, hi);
    p[4] = in->adv_type;
    p[5] = in->own_type;
    p[13] = in->chan_map;
    p[14] = in->filter;
    madv_send(h4, MADV_WAIT_PARAMS, HCI_OP_LE_SET_ADV_PARAMS, p, sizeof(p));
}

static void madv_begin_setup(struct x1e_bt_h4 *h4)
{
    // A random own address must exist; one set by the host is never replaced, pairing depends on it.
    if (h4->madv[h4->madv_cur].own_type == 0x01u && !h4->random_addr_set)
        madv_send(h4, MADV_WAIT_ADDR, HCI_OP_LE_SET_RANDOM_ADDR, h4->fallback_rand_addr, 6u);
    else
        madv_send_params(h4);
}

static void madv_finish(struct x1e_bt_h4 *h4)
{
    h4->madv_step = MADV_IDLE;
    h4->madv_wait_opcode = 0u;
    coex_flush_held_host_cmd(h4);
}

static void madv_fail(struct x1e_bt_h4 *h4, uint8_t status)
{
    h4->stats.madv_errors++;
    h4->stats.madv_last_error = status;
    h4->madv_retry_ms = madv_now(h4) + MADV_RETRY_MS;
    h4_trace(h4, "MADV inst=%u step=%u op=0x%04x FAILED st=0x%02x\n",
             h4->madv_cur + 1u, h4->madv_step, h4->madv_wait_opcode, status);
    madv_finish(h4);
}

static void madv_service(struct x1e_bt_h4 *h4)
{
    if (!h4->madv_enabled || !h4->vsc_shim || h4->madv_host_adv)
        return;
    if (h4->madv_step != MADV_IDLE || h4->coex_fsm != COEX_FSM_IDLE || h4->host_cmd_inflight ||
        h4->suppress_next_2005_cc || h4->coex_hold_tx_len != 0u)
        return;
    const uint64_t now = madv_now(h4);
    if (now < h4->madv_retry_ms)
        return;
    const uint32_t enabled = madv_count_enabled(h4);
    struct x1e_bt_h4_madv_inst *cur = &h4->madv[h4->madv_cur];
    if (h4->madv_on_air) {
        const bool keep = cur->used && cur->enabled && !cur->dirty;
        if (keep && (enabled == 1u || now - h4->madv_switch_ms < MADV_DWELL_MS))
            return;
        const uint8_t off = 0u;
        madv_send(h4, MADV_WAIT_OFF, HCI_OP_LE_SET_ADV_ENABLE, &off, 1u);
        return;
    }
    if (enabled == 0u)
        return;
    for (uint32_t i = 1u; i <= X1E_BT_H4_MADV_MAX; i++) {
        const uint32_t k = (h4->madv_cur + i) % X1E_BT_H4_MADV_MAX;
        if (h4->madv[k].used && h4->madv[k].enabled) {
            h4->madv_cur = (uint8_t)k;
            break;
        }
    }
    madv_begin_setup(h4);
}

static void madv_step_done(struct x1e_bt_h4 *h4, uint8_t status)
{
    struct x1e_bt_h4_madv_inst *in = &h4->madv[h4->madv_cur];
    switch (h4->madv_step) {
    case MADV_WAIT_OFF:
        // "Command Disallowed" means it had stopped already.
        if (status != 0x00u && status != 0x0Cu) {
            madv_fail(h4, status);
            return;
        }
        h4->madv_on_air = false;
        madv_finish(h4);
        madv_service(h4);
        return;
    case MADV_WAIT_ADDR:
        if (status != 0x00u) {
            madv_fail(h4, status);
            return;
        }
        h4->random_addr_set = true;
        madv_send_params(h4);
        return;
    case MADV_WAIT_PARAMS:
        if ((status == 0x12u || status == 0x11u) && in->adv_type >= 2u && !h4->madv_slow_nonconn) {
            h4->madv_slow_nonconn = true;
            madv_send_params(h4);
            return;
        }
        if (status != 0x00u) {
            madv_fail(h4, status);
            return;
        }
        {
            uint8_t p[32] = {0};
            p[0] = in->data_len;
            memcpy(p + 1u, in->data, in->data_len);
            madv_send(h4, MADV_WAIT_DATA, HCI_OP_LE_SET_ADV_DATA, p, sizeof(p));
        }
        return;
    case MADV_WAIT_DATA:
        if (status != 0x00u) {
            madv_fail(h4, status);
            return;
        }
        if (in->adv_type == 0x00u || in->adv_type == 0x02u) {
            const uint8_t p[32] = {0};
            madv_send(h4, MADV_WAIT_RSP, HCI_OP_LE_SET_SCAN_RSP, p, sizeof(p));
            return;
        }
        break;
    case MADV_WAIT_RSP:
        if (status != 0x00u) {
            madv_fail(h4, status);
            return;
        }
        break;
    case MADV_WAIT_ON:
        if (status != 0x00u) {
            madv_fail(h4, status);
            return;
        }
        h4->madv_on_air = true;
        h4->madv_switch_ms = madv_now(h4);
        if (h4->stats.madv_starts++ < 8u || (h4->stats.madv_starts & 0xFFu) == 0u)
            h4_trace(h4, "MADV inst=%u ON AIR type=%u own=%u int=%u/%u len=%u (enabled=%u starts=%llu)\n",
                     h4->madv_cur + 1u, in->adv_type, in->own_type, in->int_min, in->int_max, in->data_len,
                     madv_count_enabled(h4), (unsigned long long)h4->stats.madv_starts);
        madv_finish(h4);
        madv_service(h4); // the host may have changed its mind meanwhile
        return;
    default:
        return;
    }
    const uint8_t on = 1u;
    madv_send(h4, MADV_WAIT_ON, HCI_OP_LE_SET_ADV_ENABLE, &on, 1u);
}

// Handles one host command; the reply is what the instance table really holds, not a blanket success.
static bool madv_handle_host_cmd(struct x1e_bt_h4 *h4, uint16_t opcode, const uint8_t *p, uint8_t plen)
{
    uint8_t need;
    switch (opcode) {
    case BCM_OP_CREATE_MULTI_ADV_INST: need = 7u; break;
    case BCM_OP_REMOVE_MULTI_ADV_INST: need = 1u; break;
    case BCM_OP_SET_MULTI_ADV_PARAMS:  need = 8u; break;
    case BCM_OP_SET_MULTI_ADV_DATA:    need = 33u; break;
    case BCM_OP_SET_MULTI_ADV_ENABLE:  need = 2u; break;
    case BCM_OP_SET_MULTI_ADV_ADDR:    need = 8u; break;
    default: return false;
    }
    h4->stats.madv_cmds++;
    char hex[64];
    format_hex(p, plen, 16u, hex, sizeof(hex));
    uint8_t st = 0x00u;
    uint8_t id = 0u;
    if (plen < need) {
        st = 0x12u; // Invalid HCI Command Parameters
    } else if (opcode == BCM_OP_CREATE_MULTI_ADV_INST) {
        for (uint32_t i = 0u; i < X1E_BT_H4_MADV_MAX && id == 0u; i++)
            if (!h4->madv[i].used)
                id = (uint8_t)(i + 1u);
        if (id == 0u) {
            st = 0x07u; // Memory Capacity Exceeded
        } else {
            struct x1e_bt_h4_madv_inst *in = &h4->madv[id - 1u];
            memset(in, 0, sizeof(*in));
            in->used = true;
            in->own_type = p[0] & 0x01u;
            in->adv_type = 0x03u;
            in->chan_map = 0x07u;
            in->int_min = in->int_max = MADV_INT_SLOW;
        }
    } else {
        id = p[0];
        if (id == 0u || id > X1E_BT_H4_MADV_MAX || !h4->madv[id - 1u].used) {
            st = 0x12u;
        } else {
            struct x1e_bt_h4_madv_inst *in = &h4->madv[id - 1u];
            struct x1e_bt_h4_madv_inst old = *in;
            if (opcode == BCM_OP_REMOVE_MULTI_ADV_INST) {
                in->used = in->enabled = false;
            } else if (opcode == BCM_OP_SET_MULTI_ADV_PARAMS) {
                uint8_t map = p[6] & 0x07u;
                uint8_t filter = p[7];
                if (map == 0u) {
                    map = 0x07u;
                    filter = 0u;
                }
                if (p[5] > 0x04u || filter > 0x03u) {
                    st = 0x12u;
                } else {
                    in->int_min = get_le16(p + 1u);
                    in->int_max = get_le16(p + 3u);
                    // Directed advertising needs a peer address the command does not carry.
                    in->adv_type = (p[5] == 0x01u || p[5] == 0x04u) ? 0x00u : p[5];
                    in->chan_map = map;
                    in->filter = filter;
                }
            } else if (opcode == BCM_OP_SET_MULTI_ADV_DATA) {
                if (p[1] > 31u) {
                    st = 0x12u;
                } else {
                    in->data_len = p[1];
                    memset(in->data, 0, sizeof(in->data));
                    memcpy(in->data, p + 2u, p[1]);
                }
            } else if (opcode == BCM_OP_SET_MULTI_ADV_ENABLE) {
                in->enabled = p[1] != 0u;
            } else {
                in->own_type = p[1] & 0x01u;
            }
            if (memcmp(&old, in, sizeof(old)) != 0) {
                in->dirty = true;
                h4->madv_retry_ms = 0u;
            }
        }
    }
    h4_trace(h4, "TX VSC op=0x%04x len=%u [%s] MADV inst=%u -> status=0x%02x\n", opcode, plen, hex, id, st);
    const bool create = opcode == BCM_OP_CREATE_MULTI_ADV_INST && st == 0x00u;
    emit_synthetic_cc_payload(h4, opcode, st, create ? &id : NULL, create ? 1u : 0u);
    madv_service(h4);
    return true;
}

// The controller stops advertising by itself once a central has connected.
static void madv_note_le_event(struct x1e_bt_h4 *h4, const uint8_t *frame, uint8_t plen)
{
    if (plen < 5u || (frame[3] != 0x01u && frame[3] != 0x0Au) || frame[4] != 0x00u || frame[7] != 0x01u)
        return;
    if (h4->madv_on_air) {
        h4->madv_on_air = false;
        h4->madv[h4->madv_cur].enabled = false;
        h4_trace(h4, "MADV inst=%u connected\n", h4->madv_cur + 1u);
    }
    h4->madv_host_adv = false;
}

static uint64_t adv_hash(uint64_t h, const uint8_t *p, size_t n)
{
    while (n-- != 0u)
        h = (h ^ *p++) * 0x100000001B3ull; // FNV-1a
    return h;
}

// The controller drops a repeated advertiser even when its data changed, until scanning restarts. bluetoothd counts
// on seeing changed data (an AirDrop sender announces itself that way), so take the filtering over: ask for every
// report and compare address and data here. Filter_Duplicates = 2 (per scan period) stays with the controller.
static void adv_note_scan_enable(struct x1e_bt_h4 *h4, uint8_t *frame)
{
    h4->adv_dedup = (frame[4] != 0u && frame[5] == 1u);
    if (h4->adv_dedup) {
        frame[5] = 0u;
        memset(h4->adv_seen, 0, sizeof(h4->adv_seen));
        memset(h4->adv_next, 0, sizeof(h4->adv_next));
    }
}

// True when the host has already had this report. Anything not understood is passed on.
static bool adv_is_duplicate(struct x1e_bt_h4 *h4, const uint8_t *frame, uint8_t plen)
{
    const uint8_t *p = frame + 3;
    if (!h4->adv_dedup || plen < 2u || p[1] != 1u)
        return false;
    uint64_t h = 0xCBF29CE484222325ull;
    if (p[0] == 0x02u) { // event type, address type, address[6], data length, data, RSSI
        if (plen < 12u || (size_t)plen < 12u + p[10])
            return false;
        h = adv_hash(h, p + 2, 9u + p[10]);
    } else if (p[0] == 0x0Du) { // extended: 12 octets up to the set id, TX power, RSSI, interval, direct address
        if (plen < 26u || (size_t)plen < 26u + p[25] || (p[2] & 0x60u) != 0u) // not for a part of a longer report
            return false;
        h = adv_hash(h, p + 2, 12u);
        h = adv_hash(h, p + 25, 1u + p[25]);
    } else {
        return false;
    }
    if (h == 0u)
        h = 1u;
    h4->stats.adv_reports++;
    const uint32_t set = (uint32_t)(h >> 32) % X1E_BT_H4_ADV_SETS;
    for (uint32_t i = 0u; i < X1E_BT_H4_ADV_WAYS; ++i) {
        if (h4->adv_seen[set][i] == h) {
            h4->stats.adv_dups++;
            return true;
        }
    }
    h4->adv_seen[set][h4->adv_next[set]] = h;
    h4->adv_next[set] = (uint8_t)((h4->adv_next[set] + 1u) % X1E_BT_H4_ADV_WAYS);
    return false;
}

void x1e_bt_h4_set_madv_enabled(struct x1e_bt_h4 *h4, bool enabled)
{
    if (h4)
        h4->madv_enabled = enabled;
}

uint32_t x1e_bt_h4_poll(struct x1e_bt_h4 *h4)
{
    if (!h4 || !h4->madv_enabled)
        return 0u;
    if (h4->madv_step != MADV_IDLE && madv_now(h4) - h4->madv_step_ms >= MADV_STEP_TIMEOUT_MS) {
        h4->madv_on_air = true; // unknown: start over by switching it off
        madv_fail(h4, 0xFFu);
    }
    madv_service(h4);
    if (h4->madv_step != MADV_IDLE)
        return 50u;
    const uint32_t enabled = madv_count_enabled(h4);
    return (enabled > 1u || (enabled == 1u && !h4->madv_on_air)) ? 50u : 0u;
}

static void handle_tx_frame(struct x1e_bt_h4 *h4, uint8_t *frame, size_t len)
{
    const uint8_t pkt_type = frame[0];
    if (pkt_type == H4_PKT_CMD) {
        // Hold host HCI commands while an internal single-credit coex reconfig step is in flight.
        if ((h4->coex_fsm != COEX_FSM_IDLE || h4->madv_step != MADV_IDLE) && len <= sizeof(h4->coex_hold_tx_cmd) && h4->coex_hold_tx_len == 0u) {
            memcpy(h4->coex_hold_tx_cmd, frame, len);
            h4->coex_hold_tx_len = len;
            return;
        }
        h4->stats.tx_cmds++;
        const uint16_t opcode = get_le16(frame + 1);
        const uint8_t plen = frame[3];

        // Hard safety guard: never allow userland to send QCA EDL flash/patch commands.
        if (opcode == QCA_OP_EDL_PATCH) {
            h4->stats.edl_blocked++;
            h4_trace(h4, "TX CMD op=0x%04x len=%u BLOCKED_EDL -> status=0x01\n", opcode, plen);
            emit_synthetic_cc(h4, opcode, 0x01u);
            return;
        }

        if (opcode == HCI_OP_RESET) {
            h4->random_addr_set = false;
            h4->suppress_next_2005_cc = false;
            h4->deferred_tx_len = 0u;
            h4->scan_active = false;
            h4->have_legacy_scan_cmd = false;
            h4->have_ext_scan_cmd = false;
            h4->coex_reconfig_pending = false;
            h4->coex_fsm = COEX_FSM_IDLE;
            h4->coex_wait_opcode = 0u;
            h4->coex_hold_tx_len = 0u;
            madv_reset(h4);
        } else if (opcode == HCI_OP_LE_SET_RANDOM_ADDR) {
            h4->random_addr_set = true;
        } else if (opcode == HCI_OP_LE_SET_ADV_ENABLE && plen == 1u) {
            h4->madv_host_adv = frame[4] != 0u;
            h4->madv_on_air = false;
        } else if (opcode == BCM_OP_CREATE_MULTI_ADV_INST && plen >= 7u) {
            memcpy(h4->fallback_rand_addr, frame + 5u, 6u);
            h4->fallback_rand_addr[5] = (uint8_t)((h4->fallback_rand_addr[5] & 0x3Fu) | 0xC0u);
        } else if (opcode == HCI_OP_LE_SET_SCAN_PARAMS && plen == 7u && len == 11u) {
            memcpy(h4->raw_legacy_scan_cmd, frame, 11u);
            h4->have_legacy_scan_cmd = true;
            h4->scan_is_ext = false;
            const bool clamped = coex_apply_legacy_scan_cmd(h4, frame, h4->coex_enabled && h4->coex_2g_active, true);
            if (clamped) {
                h4_trace(h4, "TX CMD op=0x200b COEX_CLAMP int=0x%04x->0x%04x win=0x%04x->0x%04x\n",
                         h4->stats.last_scan_int_raw, h4->stats.last_scan_int_eff,
                         h4->stats.last_scan_win_raw, h4->stats.last_scan_win_eff);
            }
        } else if (opcode == HCI_OP_LE_SET_EXT_SCAN_PARAMS && plen >= 8u && len <= sizeof(h4->raw_ext_scan_cmd)) {
            const uint8_t n_phys = popcount_u8(frame[6]);
            if (n_phys > 0u && (size_t)plen == 3u + (size_t)n_phys * 5u && len == 4u + (size_t)plen) {
                memcpy(h4->raw_ext_scan_cmd, frame, len);
                h4->raw_ext_scan_len = len;
                h4->have_ext_scan_cmd = true;
                h4->scan_is_ext = true;
                const bool clamped = coex_apply_ext_scan_cmd(h4, frame, len, h4->coex_enabled && h4->coex_2g_active, true);
                if (clamped) {
                    h4_trace(h4, "TX CMD op=0x2041 COEX_CLAMP phys=0x%02x int=0x%04x->0x%04x win=0x%04x->0x%04x\n",
                             frame[6], h4->stats.last_scan_int_raw, h4->stats.last_scan_int_eff,
                             h4->stats.last_scan_win_raw, h4->stats.last_scan_win_eff);
                }
            }
        } else if (opcode == HCI_OP_LE_SET_SCAN_ENABLE && plen == 2u && len == 6u) {
            adv_note_scan_enable(h4, frame);
            h4->scan_active = (frame[4] != 0u);
            h4->scan_is_ext = false;
            if (h4->scan_active)
                memcpy(h4->last_legacy_enable_cmd, frame, 6u);
            else
                h4->coex_reconfig_pending = false;
        } else if (opcode == HCI_OP_LE_SET_EXT_SCAN_ENABLE && plen == 6u && len == 10u) {
            adv_note_scan_enable(h4, frame);
            h4->scan_active = (frame[4] != 0u);
            h4->scan_is_ext = true;
            if (h4->scan_active)
                memcpy(h4->last_ext_enable_cmd, frame, 10u);
            else
                h4->coex_reconfig_pending = false;
        }

        // Ensure LE Data Length Change (bit 6) and LE PHY Update Complete (bit 11) are unmasked.
        if (h4->patch_le_mask && opcode == HCI_OP_LE_SET_EVENT_MASK && plen == 8u && (frame[4] & 0x01u)) {
            if ((frame[4] & 0x40u) == 0u || (frame[5] & 0x08u) == 0u) {
                char before[32];
                format_hex(frame + 4, 8u, 8u, before, sizeof(before));
                frame[4] |= 0x40u;
                frame[5] |= 0x08u;
                h4->stats.lemask_patched++;
                char after[32];
                format_hex(frame + 4, 8u, 8u, after, sizeof(after));
                h4_trace(h4, "TX CMD op=0x2001 LE_MASK_PATCHED [%s] -> [%s]\n", before, after);
            }
        }

        // An explicit rule for one of these opcodes still wins (sysctl debug.x1e_bt_vsc_rule).
        if (h4->vsc_shim && h4->madv_enabled && opcode >= BCM_OP_CREATE_MULTI_ADV_INST &&
            opcode <= BCM_OP_SET_MULTI_ADV_ADDR) {
            bool ruled = false;
            h4_lock_rules(h4);
            for (size_t i = 0; i < X1E_BT_H4_VSC_RULES_MAX; i++)
                ruled = ruled || (h4->vsc_rules[i].used && h4->vsc_rules[i].opcode == opcode);
            h4_unlock_rules(h4);
            if (!ruled && madv_handle_host_cmd(h4, opcode, frame + 4, plen))
                return;
        }

        // Programmable command/VSC shim: explicit rule matches any opcode; default rule applies to OGF 0x3F.
        if (h4->vsc_shim) {
            struct x1e_bt_h4_vsc_rule matched;
            bool found = false;
            uint8_t def_act = X1E_BT_VSC_ACT_SYNTH;
            uint8_t def_st = 0x00u;

            h4_lock_rules(h4);
            def_act = h4->vsc_default_action;
            def_st = h4->vsc_default_status;
            for (size_t i = 0; i < X1E_BT_H4_VSC_RULES_MAX; i++) {
                if (h4->vsc_rules[i].used && h4->vsc_rules[i].opcode == opcode) {
                    matched = h4->vsc_rules[i];
                    found = true;
                    break;
                }
            }
            h4_unlock_rules(h4);

            if (found || (opcode >> 10) == 0x3Fu) {
                const uint8_t act = found ? matched.action : def_act;
                if (act == X1E_BT_VSC_ACT_PASS) {
                    char hex[64];
                    format_hex(frame + 4, plen, 16u, hex, sizeof(hex));
                    h4_trace(h4, "TX VSC op=0x%04x len=%u [%s] PASS\n", opcode, plen, hex);
                } else {
                    const uint8_t st = found ? matched.status : def_st;
                    const uint8_t *pl = found ? matched.payload : NULL;
                    const size_t pl_len = found ? matched.payload_len : 0u;
                    h4->stats.vsc_shimmed++;
                    h4->stats.last_vsc_opcode = opcode;
                    char hex[64];
                    format_hex(frame + 4, plen, 16u, hex, sizeof(hex));
                    h4_trace(h4, "TX VSC op=0x%04x len=%u [%s] SHIMMED -> status=0x%02x payload=%zu\n",
                             opcode, plen, hex, st, pl_len);
                    emit_synthetic_cc_payload(h4, opcode, st, pl, pl_len);
                    return;
                }
            }
        }

        if (h4->vsc_shim && !h4->random_addr_set && !h4->suppress_next_2005_cc &&
            len <= sizeof(h4->deferred_tx_cmd) && cmd_requires_random_addr(opcode, plen, frame)) {
            memcpy(h4->deferred_tx_cmd, frame, len);
            h4->deferred_tx_len = len;
            uint8_t cmd_2005[10] = {
                H4_PKT_CMD, 0x05u, 0x20u, 0x06u,
                h4->fallback_rand_addr[0], h4->fallback_rand_addr[1], h4->fallback_rand_addr[2],
                h4->fallback_rand_addr[3], h4->fallback_rand_addr[4], h4->fallback_rand_addr[5]
            };
            h4->suppress_next_2005_cc = true;
            h4->stats.rand_addr_injected++;
            h4_trace(h4, "TX CMD op=0x%04x DEFERRED -> INJECT 0x2005 rand=%02x:%02x:%02x:%02x:%02x:%02x\n",
                     opcode,
                     h4->fallback_rand_addr[5], h4->fallback_rand_addr[4], h4->fallback_rand_addr[3],
                     h4->fallback_rand_addr[2], h4->fallback_rand_addr[1], h4->fallback_rand_addr[0]);
            send_frame_to_uart(h4, cmd_2005, sizeof(cmd_2005));
            return;
        }

        char hex[64];
        format_hex(frame + 4, plen, 16u, hex, sizeof(hex));
        h4_trace(h4, "TX CMD op=0x%04x len=%u [%s]\n", opcode, plen, hex);
        h4->host_cmd_inflight = true;
        h4->host_inflight_opcode = opcode;
    } else if (pkt_type == H4_PKT_ACL) {
        h4->stats.tx_acls++;
        if (should_trace_data_frame(h4, h4->stats.tx_acls))
            h4_trace(h4, "TX ACL handle=0x%04x len=%u\n", get_le16(frame + 1) & 0x0FFFu, get_le16(frame + 3));
    } else if (pkt_type == H4_PKT_SCO) {
        h4->stats.tx_scos++;
        if (should_trace_data_frame(h4, h4->stats.tx_scos))
            h4_trace(h4, "TX SCO handle=0x%04x len=%u\n", get_le16(frame + 1) & 0x0FFFu, frame[3]);
    } else if (pkt_type == H4_PKT_ISO) {
        h4->stats.tx_isos++;
        if (should_trace_data_frame(h4, h4->stats.tx_isos))
            h4_trace(h4, "TX ISO handle=0x%04x len=%u\n", get_le16(frame + 1) & 0x0FFFu, get_le16(frame + 3) & 0x3FFFu);
    }

    send_frame_to_uart(h4, frame, len);
}

static void handle_rx_frame(struct x1e_bt_h4 *h4, uint8_t *frame, size_t len)
{
    const uint8_t pkt_type = frame[0];
    if (pkt_type == H4_PKT_EVT) {
        h4->stats.rx_evts++;
        const uint8_t evt = frame[1];
        const uint8_t plen = frame[2];
        if (evt == 0x0Eu && plen >= 4u && get_le16(frame + 4) == HCI_OP_LE_SET_RANDOM_ADDR &&
            h4->suppress_next_2005_cc) {
            h4->suppress_next_2005_cc = false;
            h4->random_addr_set = (frame[6] == 0x00u);
            const size_t def_len = h4->deferred_tx_len;
            h4_trace(h4, "RX EVT 0x0e (CC op=0x2005 st=0x%02x) SUPPRESSED -> FLUSH DEFERRED len=%zu\n",
                     frame[6], def_len);
            if (def_len > 0u && def_len <= sizeof(h4->deferred_tx_cmd)) {
                uint8_t local_cmd[64];
                memcpy(local_cmd, h4->deferred_tx_cmd, def_len);
                h4->deferred_tx_len = 0u;
                if (def_len >= 4u && local_cmd[0] == H4_PKT_CMD) {
                    h4->host_cmd_inflight = true;
                    h4->host_inflight_opcode = get_le16(local_cmd + 1u);
                }
                send_frame_to_uart(h4, local_cmd, def_len);
            } else {
                h4->deferred_tx_len = 0u;
            }
            return;
        }
        if (h4->madv_step != MADV_IDLE &&
            ((evt == 0x0Eu && plen >= 4u && get_le16(frame + 4) == h4->madv_wait_opcode) ||
             (evt == 0x0Fu && plen >= 4u && get_le16(frame + 5) == h4->madv_wait_opcode))) {
            madv_step_done(h4, evt == 0x0Eu ? frame[6] : frame[3]);
            if (h4->coex_reconfig_pending)
                coex_try_start_reconfig(h4);
            return;
        }
        if (evt == 0x3Eu) {
            if (adv_is_duplicate(h4, frame, plen))
                return;
            madv_note_le_event(h4, frame, plen);
        }
        // Internal single-credit coex scan reconfiguration state machine
        if (evt == 0x0Eu && plen >= 4u && h4->coex_fsm != COEX_FSM_IDLE &&
            get_le16(frame + 4) == h4->coex_wait_opcode) {
            const uint8_t st = frame[6];
            const uint8_t cur_fsm = h4->coex_fsm;
            if (cur_fsm == COEX_FSM_WAIT_DISABLE_CC) {
                if (st != 0x00u) {
                    h4->coex_fsm = COEX_FSM_IDLE;
                    h4->coex_wait_opcode = 0u;
                    h4_trace(h4, "COEX RECONF step1 failed st=0x%02x, abort\n", st);
                    coex_flush_held_host_cmd(h4);
                    return;
                }
                if (h4->scan_is_ext && h4->have_ext_scan_cmd && h4->raw_ext_scan_len <= sizeof(h4->raw_ext_scan_cmd)) {
                    uint8_t cmd[sizeof(h4->raw_ext_scan_cmd)];
                    memcpy(cmd, h4->raw_ext_scan_cmd, h4->raw_ext_scan_len);
                    (void)coex_apply_ext_scan_cmd(h4, cmd, h4->raw_ext_scan_len, h4->coex_enabled && h4->coex_2g_active, true);
                    h4->coex_fsm = COEX_FSM_WAIT_PARAMS_CC;
                    h4->coex_wait_opcode = HCI_OP_LE_SET_EXT_SCAN_PARAMS;
                    send_frame_to_uart(h4, cmd, h4->raw_ext_scan_len);
                } else if (!h4->scan_is_ext && h4->have_legacy_scan_cmd) {
                    uint8_t cmd[11];
                    memcpy(cmd, h4->raw_legacy_scan_cmd, sizeof(cmd));
                    (void)coex_apply_legacy_scan_cmd(h4, cmd, h4->coex_enabled && h4->coex_2g_active, true);
                    h4->coex_fsm = COEX_FSM_WAIT_PARAMS_CC;
                    h4->coex_wait_opcode = HCI_OP_LE_SET_SCAN_PARAMS;
                    send_frame_to_uart(h4, cmd, sizeof(cmd));
                } else {
                    h4->coex_fsm = COEX_FSM_IDLE;
                    h4->coex_wait_opcode = 0u;
                    coex_flush_held_host_cmd(h4);
                }
                return;
            }
            if (cur_fsm == COEX_FSM_WAIT_PARAMS_CC) {
                h4->coex_fsm = COEX_FSM_WAIT_ENABLE_CC;
                if (h4->scan_is_ext) {
                    uint8_t cmd[10];
                    if (h4->last_ext_enable_cmd[0] == H4_PKT_CMD)
                        memcpy(cmd, h4->last_ext_enable_cmd, sizeof(cmd));
                    else {
                        static const uint8_t kDefExtEn[10] = {H4_PKT_CMD, 0x42u, 0x20u, 0x06u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
                        memcpy(cmd, kDefExtEn, sizeof(cmd));
                    }
                    h4->coex_wait_opcode = HCI_OP_LE_SET_EXT_SCAN_ENABLE;
                    send_frame_to_uart(h4, cmd, sizeof(cmd));
                } else {
                    uint8_t cmd[6];
                    if (h4->last_legacy_enable_cmd[0] == H4_PKT_CMD)
                        memcpy(cmd, h4->last_legacy_enable_cmd, sizeof(cmd));
                    else {
                        static const uint8_t kDefLegEn[6] = {H4_PKT_CMD, 0x0Cu, 0x20u, 0x02u, 0x01u, 0x00u};
                        memcpy(cmd, kDefLegEn, sizeof(cmd));
                    }
                    h4->coex_wait_opcode = HCI_OP_LE_SET_SCAN_ENABLE;
                    send_frame_to_uart(h4, cmd, sizeof(cmd));
                }
                h4->stats.coex_reconfigs++;
                return;
            }
            // COEX_FSM_WAIT_ENABLE_CC done
            h4->coex_fsm = COEX_FSM_IDLE;
            h4->coex_wait_opcode = 0u;
            h4_trace(h4, "COEX RECONF complete (coex_2g=%u st=0x%02x eff=%u/%u)\n",
                     h4->coex_2g_active ? 1u : 0u, st, h4->stats.last_scan_int_eff, h4->stats.last_scan_win_eff);
            coex_flush_held_host_cmd(h4);
            if (h4->coex_reconfig_pending)
                coex_try_start_reconfig(h4);
            return;
        }
        if ((evt == 0x0Eu && plen >= 4u && h4->host_cmd_inflight && get_le16(frame + 4) == h4->host_inflight_opcode) ||
            (evt == 0x0Fu && plen >= 4u && h4->host_cmd_inflight && get_le16(frame + 5) == h4->host_inflight_opcode)) {
            h4->host_cmd_inflight = false;
            h4->host_inflight_opcode = 0u;
        }
        if (h4->vsc_shim && evt == 0x0Eu && plen == 0x44u &&
            get_le16(frame + 4) == HCI_OP_READ_LOCAL_SUPP_CMDS && frame[6] == 0x00u) {
            if ((frame[7u + 18u] & 0x08u) == 0u) {
                frame[7u + 18u] |= 0x08u;
                h4_trace(h4, "RX EVT 0x0e (0x1002) PATCHED cmd_mask[18] |= 0x08\n");
            }
        }
        char hex[64];
        format_hex(frame + 3, plen, 16u, hex, sizeof(hex));
        if (evt == 0x0Eu && plen >= 4u) {
            h4_trace(h4, "RX EVT 0x0e (CC op=0x%04x st=0x%02x) len=%u [%s]\n",
                     get_le16(frame + 4), frame[6], plen, hex);
        } else if (evt == 0x0Fu && plen >= 4u) {
            h4_trace(h4, "RX EVT 0x0f (CS op=0x%04x st=0x%02x) len=%u [%s]\n",
                     get_le16(frame + 5), frame[3], plen, hex);
        } else {
            h4_trace(h4, "RX EVT 0x%02x len=%u [%s]\n", evt, plen, hex);
        }
    } else if (pkt_type == H4_PKT_ACL) {
        h4->stats.rx_acls++;
        if (should_trace_data_frame(h4, h4->stats.rx_acls))
            h4_trace(h4, "RX ACL handle=0x%04x len=%u\n", get_le16(frame + 1) & 0x0FFFu, get_le16(frame + 3));
    } else if (pkt_type == H4_PKT_SCO) {
        h4->stats.rx_scos++;
        if (should_trace_data_frame(h4, h4->stats.rx_scos))
            h4_trace(h4, "RX SCO handle=0x%04x len=%u\n", get_le16(frame + 1) & 0x0FFFu, frame[3]);
    } else if (pkt_type == H4_PKT_ISO) {
        h4->stats.rx_isos++;
        if (should_trace_data_frame(h4, h4->stats.rx_isos))
            h4_trace(h4, "RX ISO handle=0x%04x len=%u\n", get_le16(frame + 1) & 0x0FFFu, get_le16(frame + 3) & 0x3FFFu);
    }

    uint16_t dlc_handle = 0u;
    const bool inject_dlc = h4->patch_le_mask && pkt_type == H4_PKT_EVT && le_dlc_track_event(h4, frame, &dlc_handle);
    if (h4->ops.emit_to_host)
        (void)h4->ops.emit_to_host(h4->ops.ctx, frame, len);
    if (inject_dlc)
        emit_default_data_length(h4, dlc_handle);
    if (h4->coex_reconfig_pending)
        coex_try_start_reconfig(h4);
    madv_service(h4);
}

void x1e_bt_h4_init(struct x1e_bt_h4 *h4, const struct x1e_bt_h4_ops *ops,
                    bool patch_le_mask, bool vsc_shim, bool trace_enabled)
{
    if (!h4)
        return;
    memset(h4, 0, sizeof(*h4));
    if (ops)
        h4->ops = *ops;
    h4->patch_le_mask = patch_le_mask;
    h4->vsc_shim = vsc_shim;
    h4->trace_enabled = trace_enabled;
    h4->trace_data = false;
    h4->coex_enabled = true;
    h4->madv_enabled = true;
    // Default Static Random Address (LSB-first; MSB top two bits = 11)
    static const uint8_t kDefaultRand[6] = {0x03u, 0x00u, 0x45u, 0x31u, 0x58u, 0xC2u};
    memcpy(h4->fallback_rand_addr, kDefaultRand, sizeof(kDefaultRand));
    load_default_vsc_rules_locked(h4);
}

void x1e_bt_h4_set_trace_data(struct x1e_bt_h4 *h4, bool enabled)
{
    if (!h4)
        return;
    h4->trace_data = enabled;
}

void x1e_bt_h4_set_coex_enabled(struct x1e_bt_h4 *h4, bool enabled)
{
    if (!h4)
        return;
    h4->coex_enabled = enabled;
    if (!enabled)
        h4->coex_reconfig_pending = false;
}

void x1e_bt_h4_set_coex_2g(struct x1e_bt_h4 *h4, bool active)
{
    if (!h4 || h4->coex_2g_active == active)
        return;
    h4->coex_2g_active = active;
    h4_trace(h4, "COEX_2G -> %u (coex_en=%u scan_active=%u ext=%u)\n",
             active ? 1u : 0u, h4->coex_enabled ? 1u : 0u,
             h4->scan_active ? 1u : 0u, h4->scan_is_ext ? 1u : 0u);
    if (h4->coex_enabled && h4->scan_active &&
        ((h4->scan_is_ext && h4->have_ext_scan_cmd) || (!h4->scan_is_ext && h4->have_legacy_scan_cmd))) {
        h4->coex_reconfig_pending = true;
        coex_try_start_reconfig(h4);
    }
}

void x1e_bt_h4_reset(struct x1e_bt_h4 *h4)
{
    if (!h4)
        return;
    h4->tx_pos = 0;
    h4->tx_expected = 0;
    h4->rx_pos = 0;
    h4->rx_expected = 0;
    // Preserve peer_asleep and coex_enabled/coex_2g_active across TTY reopen.
    h4->random_addr_set = false;
    h4->suppress_next_2005_cc = false;
    h4->deferred_tx_len = 0u;
    h4->scan_active = false;
    h4->have_legacy_scan_cmd = false;
    h4->have_ext_scan_cmd = false;
    h4->host_cmd_inflight = false;
    h4->host_inflight_opcode = 0u;
    h4->coex_reconfig_pending = false;
    h4->coex_fsm = COEX_FSM_IDLE;
    h4->coex_wait_opcode = 0u;
    h4->coex_hold_tx_len = 0u;
    madv_reset(h4);
    memset(h4->le_dlc_seen, 0, sizeof(h4->le_dlc_seen));
}

void x1e_bt_h4_feed_tx(struct x1e_bt_h4 *h4, const uint8_t *data, size_t len)
{
    if (!h4 || (!data && len))
        return;

    for (size_t i = 0; i < len; i++) {
        const uint8_t b = data[i];
        if (h4->tx_pos == 0u) {
            if (h4_header_size(b) == 0u) {
                h4->stats.tx_resyncs++;
                continue;
            }
            h4->tx_buf[h4->tx_pos++] = b;
            h4->tx_expected = 0u;
            continue;
        }

        h4->tx_buf[h4->tx_pos++] = b;
        const size_t hdr = h4_header_size(h4->tx_buf[0]);
        if (h4->tx_pos == hdr) {
            h4->tx_expected = h4_total_length(h4->tx_buf);
            if (h4->tx_expected == 0u || h4->tx_expected > X1E_BT_H4_FRAME_MAX) {
                h4->stats.tx_resyncs++;
                h4->tx_pos = 0u;
                h4->tx_expected = 0u;
                continue;
            }
        }
        if (h4->tx_expected && h4->tx_pos == h4->tx_expected) {
            handle_tx_frame(h4, h4->tx_buf, h4->tx_pos);
            h4->tx_pos = 0u;
            h4->tx_expected = 0u;
        }
    }
}

void x1e_bt_h4_feed_rx(struct x1e_bt_h4 *h4, const uint8_t *data, size_t len)
{
    if (!h4 || (!data && len))
        return;

    for (size_t i = 0; i < len; i++) {
        const uint8_t b = data[i];
        if (h4->rx_pos == 0u) {
            if (b == H4_IBS_WAKE_IND || b == H4_IBS_SLEEP_IND || b == H4_IBS_WAKE_ACK) {
                h4->stats.ibs_stripped++;
                if (b == H4_IBS_WAKE_IND) {
                    h4->stats.ibs_wake_ind_rx++;
                    h4->peer_asleep = false;
                    if (h4->ops.emit_to_uart) {
                        const uint8_t wack = H4_IBS_WAKE_ACK;
                        (void)h4->ops.emit_to_uart(h4->ops.ctx, &wack, 1u);
                        h4->stats.ibs_wake_ack_tx++;
                    }
                } else if (b == H4_IBS_SLEEP_IND) {
                    h4->stats.ibs_sleep_ind_rx++;
                    h4->peer_asleep = true;
                } else {
                    h4->peer_asleep = false;
                }
                continue;
            }
            if (h4_header_size(b) == 0u) {
                h4->stats.rx_resyncs++;
                continue;
            }
            h4->rx_buf[h4->rx_pos++] = b;
            h4->rx_expected = 0u;
            continue;
        }

        h4->rx_buf[h4->rx_pos++] = b;
        const size_t hdr = h4_header_size(h4->rx_buf[0]);
        if (h4->rx_pos == hdr) {
            h4->rx_expected = h4_total_length(h4->rx_buf);
            if (h4->rx_expected == 0u || h4->rx_expected > X1E_BT_H4_FRAME_MAX) {
                h4->stats.rx_resyncs++;
                h4->rx_pos = 0u;
                h4->rx_expected = 0u;
                continue;
            }
        }
        if (h4->rx_expected && h4->rx_pos == h4->rx_expected) {
            handle_rx_frame(h4, h4->rx_buf, h4->rx_pos);
            h4->rx_pos = 0u;
            h4->rx_expected = 0u;
        }
    }
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int parse_hex_u8(const char *s, uint8_t *out)
{
    int hi = hex_nibble(s[0]);
    int lo = hex_nibble(s[1]);
    if (hi < 0 || lo < 0)
        return -1;
    *out = (uint8_t)((hi << 4) | lo);
    return 0;
}

static int parse_hex_u16_opt_prefix(const char *s, size_t len, uint16_t *out)
{
    if (len == 6u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2u;
        len -= 2u;
    }
    if (len != 4u)
        return -1;
    uint8_t hi = 0, lo = 0;
    if (parse_hex_u8(s, &hi) != 0 || parse_hex_u8(s + 2u, &lo) != 0)
        return -1;
    *out = ((uint16_t)hi << 8) | (uint16_t)lo;
    return 0;
}

void x1e_bt_h4_load_default_vsc_rules(struct x1e_bt_h4 *h4)
{
    if (!h4)
        return;
    h4_lock_rules(h4);
    load_default_vsc_rules_locked(h4);
    h4_unlock_rules(h4);
}

int x1e_bt_h4_set_vsc_rule(struct x1e_bt_h4 *h4, uint16_t opcode, uint8_t action,
                           uint8_t status, const uint8_t *payload, size_t payload_len)
{
    if (!h4)
        return -1;
    h4_lock_rules(h4);
    int rc = set_vsc_rule_locked(h4, opcode, action, status, payload, payload_len);
    h4_unlock_rules(h4);
    return rc;
}

int x1e_bt_h4_del_vsc_rule(struct x1e_bt_h4 *h4, uint16_t opcode)
{
    if (!h4)
        return -1;
    int rc = -1;
    h4_lock_rules(h4);
    for (size_t i = 0; i < X1E_BT_H4_VSC_RULES_MAX; i++) {
        if (h4->vsc_rules[i].used && h4->vsc_rules[i].opcode == opcode) {
            memset(&h4->vsc_rules[i], 0, sizeof(h4->vsc_rules[i]));
            rc = 0;
            break;
        }
    }
    h4_unlock_rules(h4);
    return rc;
}

void x1e_bt_h4_clear_vsc_rules(struct x1e_bt_h4 *h4)
{
    if (!h4)
        return;
    h4_lock_rules(h4);
    clear_vsc_rules_locked(h4);
    h4_unlock_rules(h4);
}

int x1e_bt_h4_apply_vsc_cmd(struct x1e_bt_h4 *h4, const char *cmd)
{
    if (!h4 || !cmd)
        return -1;

    while (*cmd == ' ' || *cmd == '\t' || *cmd == '\r' || *cmd == '\n')
        cmd++;
    size_t len = strlen(cmd);
    while (len > 0u && (cmd[len - 1u] == ' ' || cmd[len - 1u] == '\t' ||
                        cmd[len - 1u] == '\r' || cmd[len - 1u] == '\n')) {
        len--;
    }
    if (len == 0u)
        return -1;

    if (len == 5u && strncmp(cmd, "reset", 5u) == 0) {
        x1e_bt_h4_load_default_vsc_rules(h4);
        return 0;
    }
    if (len == 5u && strncmp(cmd, "clear", 5u) == 0) {
        x1e_bt_h4_clear_vsc_rules(h4);
        return 0;
    }

    const char *eq = NULL;
    for (size_t i = 0; i < len; i++) {
        if (cmd[i] == '=') {
            eq = cmd + i;
            break;
        }
    }
    if (!eq)
        return -1;

    const size_t key_len = (size_t)(eq - cmd);
    const char *val = eq + 1u;
    const size_t val_len = len - key_len - 1u;
    if (key_len == 0u || val_len == 0u)
        return -1;

    if (key_len == 7u && strncmp(cmd, "default", 7u) == 0) {
        if (val_len == 4u && strncmp(val, "pass", 4u) == 0) {
            h4_lock_rules(h4);
            h4->vsc_default_action = X1E_BT_VSC_ACT_PASS;
            h4_unlock_rules(h4);
            return 0;
        }
        if (val_len == 2u) {
            uint8_t st = 0;
            if (parse_hex_u8(val, &st) != 0)
                return -1;
            h4_lock_rules(h4);
            h4->vsc_default_action = X1E_BT_VSC_ACT_SYNTH;
            h4->vsc_default_status = st;
            h4_unlock_rules(h4);
            return 0;
        }
        return -1;
    }

    if (key_len == 3u && strncmp(cmd, "del", 3u) == 0) {
        uint16_t opcode = 0;
        if (parse_hex_u16_opt_prefix(val, val_len, &opcode) != 0)
            return -1;
        return x1e_bt_h4_del_vsc_rule(h4, opcode);
    }

    uint16_t opcode = 0;
    if (parse_hex_u16_opt_prefix(cmd, key_len, &opcode) != 0)
        return -1;
    if (opcode == QCA_OP_EDL_PATCH)
        return -1;

    if (val_len == 4u && strncmp(val, "pass", 4u) == 0)
        return x1e_bt_h4_set_vsc_rule(h4, opcode, X1E_BT_VSC_ACT_PASS, 0x00u, NULL, 0u);

    uint8_t st = 0;
    if (val_len < 2u || parse_hex_u8(val, &st) != 0)
        return -1;

    uint8_t payload[X1E_BT_H4_VSC_PAYLOAD_MAX];
    size_t plen = 0u;
    if (val_len > 2u) {
        if (val[2] != ':')
            return -1;
        const char *phex = val + 3u;
        const size_t phex_len = val_len - 3u;
        if ((phex_len & 1u) != 0u || phex_len > X1E_BT_H4_VSC_PAYLOAD_MAX * 2u)
            return -1;
        plen = phex_len / 2u;
        for (size_t i = 0; i < plen; i++) {
            if (parse_hex_u8(phex + i * 2u, &payload[i]) != 0)
                return -1;
        }
    }

    return x1e_bt_h4_set_vsc_rule(h4, opcode, X1E_BT_VSC_ACT_SYNTH, st, payload, plen);
}

size_t x1e_bt_h4_format_vsc_rules(struct x1e_bt_h4 *h4, char *buf, size_t buf_sz)
{
    if (!h4 || !buf || buf_sz == 0u)
        return 0u;

    h4_lock_rules(h4);
    size_t pos = 0u;
    int w = 0;
    if (h4->vsc_default_action == X1E_BT_VSC_ACT_PASS) {
        w = snprintf(buf, buf_sz, "default=pass");
    } else {
        w = snprintf(buf, buf_sz, "default=%02x", h4->vsc_default_status);
    }
    if (w > 0)
        pos = (size_t)w < buf_sz ? (size_t)w : buf_sz - 1u;

    for (size_t i = 0; i < X1E_BT_H4_VSC_RULES_MAX && pos + 1u < buf_sz; i++) {
        const struct x1e_bt_h4_vsc_rule *r = &h4->vsc_rules[i];
        if (!r->used)
            continue;
        if (r->action == X1E_BT_VSC_ACT_PASS) {
            w = snprintf(buf + pos, buf_sz - pos, " %04x=pass", r->opcode);
            if (w > 0)
                pos += (size_t)w < (buf_sz - pos) ? (size_t)w : (buf_sz - pos - 1u);
            continue;
        }
        w = snprintf(buf + pos, buf_sz - pos, " %04x=%02x", r->opcode, r->status);
        if (w > 0)
            pos += (size_t)w < (buf_sz - pos) ? (size_t)w : (buf_sz - pos - 1u);
        if (r->payload_len > 0u && pos + 2u < buf_sz) {
            buf[pos++] = ':';
            for (size_t j = 0; j < r->payload_len && pos + 3u <= buf_sz; j++) {
                w = snprintf(buf + pos, buf_sz - pos, "%02x", r->payload[j]);
                if (w > 0)
                    pos += (size_t)w < (buf_sz - pos) ? (size_t)w : (buf_sz - pos - 1u);
            }
        }
    }
    h4_unlock_rules(h4);
    buf[pos < buf_sz ? pos : buf_sz - 1u] = '\0';
    return pos;
}
