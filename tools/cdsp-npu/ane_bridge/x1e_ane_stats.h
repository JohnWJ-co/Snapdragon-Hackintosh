/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef X1E_ANE_STATS_H
#define X1E_ANE_STATS_H

#include <stdint.h>

#define X1E_ANE_BRIDGE_STATS_PATH    "/var/run/x1e-ane-bridge.stats"
#define X1E_ANE_BRIDGE_STATS_MAGIC   0x58314153u /* "X1AS" */
#define X1E_ANE_BRIDGE_STATS_VER     1u
#define X1E_ANE_MAX_FALLBACK_REASONS 8u

typedef struct __attribute__((packed, aligned(4))) {
    char     reason[64];
    uint64_t count;
} x1e_ane_fallback_entry_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;
    uint32_t version;
    uint64_t compile_ok;
    uint64_t compile_fallback;
    uint64_t eval_ok;
    uint64_t eval_err;
    uint64_t host_copy_bytes;
    uint64_t last_update_sec;
    uint32_t n_reasons;
    uint32_t reserved;
    x1e_ane_fallback_entry_t reasons[X1E_ANE_MAX_FALLBACK_REASONS];
} x1e_ane_bridge_stats_t;

#endif /* X1E_ANE_STATS_H */
