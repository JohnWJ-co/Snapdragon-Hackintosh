// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EBtH4: Clean-room HCI H4 streaming packetizer, IBS stripper, and macOS bluetoothd adapter.

#ifndef X1E_BT_H4_H
#define X1E_BT_H4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_BT_H4_FRAME_MAX       2048u
#define X1E_BT_H4_VSC_RULES_MAX   16u
#define X1E_BT_H4_VSC_PAYLOAD_MAX 32u
#define X1E_BT_H4_MADV_MAX        8u
#define X1E_BT_H4_LE_LINKS_MAX    16u
#define X1E_BT_H4_ADV_SETS        64u // remembered advertising reports: sets of X1E_BT_H4_ADV_WAYS
#define X1E_BT_H4_ADV_WAYS        4u

enum x1e_bt_h4_vsc_action {
    X1E_BT_VSC_ACT_SYNTH = 0,
    X1E_BT_VSC_ACT_PASS  = 1
};

struct x1e_bt_h4_vsc_rule {
    bool used;
    uint16_t opcode;
    uint8_t action;      // X1E_BT_VSC_ACT_SYNTH or X1E_BT_VSC_ACT_PASS
    uint8_t status;      // HCI status byte (e.g. 0x00 or 0x01)
    uint8_t payload_len; // 0..X1E_BT_H4_VSC_PAYLOAD_MAX
    uint8_t payload[X1E_BT_H4_VSC_PAYLOAD_MAX];
};

// One advertising instance as created by the host with the vendor multi-advertising commands.
struct x1e_bt_h4_madv_inst {
    bool used;
    bool enabled;
    bool dirty;          // on air with outdated parameters or data
    uint8_t adv_type;    // HCI LE Set Advertising Parameters: Advertising_Type
    uint8_t own_type;    // 0 public, 1 random
    uint8_t chan_map;
    uint8_t filter;
    uint16_t int_min;    // 0.625 ms units
    uint16_t int_max;
    uint8_t data_len;
    uint8_t data[31];
};

struct x1e_bt_h4_ops {
    void *ctx;
    int (*emit_to_uart)(void *ctx, const uint8_t *data, size_t len);
    int (*emit_to_host)(void *ctx, const uint8_t *data, size_t len);
    uint64_t (*now_ms)(void *ctx);
    void (*trace)(void *ctx, const char *line, size_t len);
    void (*lock_rules)(void *ctx);
    void (*unlock_rules)(void *ctx);
};

struct x1e_bt_h4_stats {
    uint64_t tx_cmds;
    uint64_t tx_acls;
    uint64_t tx_scos;
    uint64_t tx_isos;
    uint64_t rx_evts;
    uint64_t rx_acls;
    uint64_t rx_scos;
    uint64_t rx_isos;
    uint64_t ibs_stripped;
    uint64_t ibs_wake_ind_rx;
    uint64_t ibs_wake_ack_tx;
    uint64_t ibs_sleep_ind_rx;
    uint64_t ibs_wake_ind_tx;
    uint64_t edl_blocked;
    uint64_t vsc_shimmed;
    uint64_t lemask_patched;
    uint64_t le_dlc_injected;
    uint64_t tx_resyncs;
    uint64_t rx_resyncs;
    uint64_t rand_addr_injected;
    uint16_t last_vsc_opcode;
    uint64_t coex_scan_clamped;
    uint64_t coex_reconfigs;
    uint16_t last_scan_win_raw;
    uint16_t last_scan_int_raw;
    uint16_t last_scan_win_eff;
    uint16_t last_scan_int_eff;
    uint64_t madv_cmds;     // host multi-advertising commands handled
    uint64_t madv_starts;   // advertising enables the controller accepted
    uint64_t madv_errors;   // controller rejected or did not answer a step
    uint8_t madv_last_error;
    uint64_t adv_reports;   // advertising reports seen while the host wants duplicates filtered
    uint64_t adv_dups;      // of those, not passed on
};

struct x1e_bt_h4 {
    struct x1e_bt_h4_ops ops;
    bool patch_le_mask;
    bool vsc_shim;
    bool trace_enabled;
    bool trace_data;
    bool peer_asleep;
    bool random_addr_set;
    bool suppress_next_2005_cc;
    uint8_t fallback_rand_addr[6];
    uint8_t deferred_tx_cmd[64];
    size_t deferred_tx_len;

    // Stage 5 AirDrop A3: Clean-room 2.4 GHz BLE scan duty-cycle coexistence
    bool coex_enabled;
    bool coex_2g_active;
    bool scan_active;
    bool scan_is_ext;
    bool have_legacy_scan_cmd;
    bool have_ext_scan_cmd;
    uint8_t raw_legacy_scan_cmd[11];
    uint8_t raw_ext_scan_cmd[32];
    size_t raw_ext_scan_len;
    uint8_t last_legacy_enable_cmd[6];
    uint8_t last_ext_enable_cmd[10];
    bool host_cmd_inflight;
    uint16_t host_inflight_opcode;
    bool coex_reconfig_pending;
    uint8_t coex_fsm; // 0=IDLE, 1=WAIT_DISABLE_CC, 2=WAIT_PARAMS_CC, 3=WAIT_ENABLE_CC
    uint16_t coex_wait_opcode;
    uint8_t coex_hold_tx_cmd[264];
    size_t coex_hold_tx_len;

    // Multi-advertising on top of the controller's single legacy advertiser
    bool madv_enabled;
    struct x1e_bt_h4_madv_inst madv[X1E_BT_H4_MADV_MAX]; // instance id = index + 1
    uint8_t madv_cur;       // index on air or being set up
    bool madv_on_air;
    bool madv_host_adv;     // the host drives the legacy advertiser itself
    bool madv_slow_nonconn; // controller wants >= 100 ms for non-connectable advertising
    uint8_t madv_step;
    uint16_t madv_wait_opcode;
    uint64_t madv_step_ms;
    uint64_t madv_switch_ms;
    uint64_t madv_retry_ms;

    uint8_t tx_buf[X1E_BT_H4_FRAME_MAX];
    size_t tx_pos;
    size_t tx_expected;

    uint8_t rx_buf[X1E_BT_H4_FRAME_MAX];
    size_t rx_pos;
    size_t rx_expected;

    // LE links whose controller has already reported a Data Length Change (handle + 1; 0 = free slot)
    uint16_t le_dlc_seen[X1E_BT_H4_LE_LINKS_MAX];

    // Duplicate filtering by content: the controller's own filter goes by address and hides changed data
    bool adv_dedup;
    uint8_t adv_next[X1E_BT_H4_ADV_SETS];
    uint64_t adv_seen[X1E_BT_H4_ADV_SETS][X1E_BT_H4_ADV_WAYS]; // 0 = free

    uint8_t vsc_default_action;
    uint8_t vsc_default_status;
    struct x1e_bt_h4_vsc_rule vsc_rules[X1E_BT_H4_VSC_RULES_MAX];

    struct x1e_bt_h4_stats stats;
};

void x1e_bt_h4_init(struct x1e_bt_h4 *h4, const struct x1e_bt_h4_ops *ops,
                    bool patch_le_mask, bool vsc_shim, bool trace_enabled);
void x1e_bt_h4_set_trace_data(struct x1e_bt_h4 *h4, bool enabled);
void x1e_bt_h4_set_coex_enabled(struct x1e_bt_h4 *h4, bool enabled);
void x1e_bt_h4_set_coex_2g(struct x1e_bt_h4 *h4, bool active);
void x1e_bt_h4_set_madv_enabled(struct x1e_bt_h4 *h4, bool enabled);
// Advances the advertising rotation; returns the ms until it wants to be called again (0 = nothing to do).
uint32_t x1e_bt_h4_poll(struct x1e_bt_h4 *h4);
void x1e_bt_h4_reset(struct x1e_bt_h4 *h4);
void x1e_bt_h4_feed_tx(struct x1e_bt_h4 *h4, const uint8_t *data, size_t len);
void x1e_bt_h4_feed_rx(struct x1e_bt_h4 *h4, const uint8_t *data, size_t len);

void x1e_bt_h4_load_default_vsc_rules(struct x1e_bt_h4 *h4);
int x1e_bt_h4_set_vsc_rule(struct x1e_bt_h4 *h4, uint16_t opcode, uint8_t action,
                           uint8_t status, const uint8_t *payload, size_t payload_len);
int x1e_bt_h4_del_vsc_rule(struct x1e_bt_h4 *h4, uint16_t opcode);
void x1e_bt_h4_clear_vsc_rules(struct x1e_bt_h4 *h4);
int x1e_bt_h4_apply_vsc_cmd(struct x1e_bt_h4 *h4, const char *cmd);
size_t x1e_bt_h4_format_vsc_rules(struct x1e_bt_h4 *h4, char *buf, size_t buf_sz);

#ifdef __cplusplus
}
#endif

#endif // X1E_BT_H4_H
