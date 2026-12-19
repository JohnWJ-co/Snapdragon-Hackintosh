/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef X1E_NPUD_PROTO_H
#define X1E_NPUD_PROTO_H

#include <stdint.h>

#define X1E_NPUD_SOCK_PATH "/var/run/x1e-npud.sock"
#define X1E_NPUD_MAGIC     0x58314E44u /* "X1ND" */

enum {
    X1E_NPUD_CMD_HELLO        = 1u,
    X1E_NPUD_CMD_GET_INFO     = 2u,
    X1E_NPUD_CMD_ALLOC_SHM    = 3u,
    X1E_NPUD_CMD_FREE_SHM     = 4u,
    X1E_NPUD_CMD_MODULE_OPEN  = 5u,
    X1E_NPUD_CMD_MODULE_CLOSE = 6u,
    X1E_NPUD_CMD_PERF_VOTE    = 7u,
    X1E_NPUD_CMD_INVOKE       = 8u,
    X1E_NPUD_CMD_STATS        = 9u,
    X1E_NPUD_CMD_IMPORT_IOSURF = 10u,
    X1E_NPUD_CMD_SURFACE_RW   = 11u,
    X1E_NPUD_CMD_BATCH_EXEC   = 12u,
};

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;
    uint16_t cmd;
    uint16_t flags;
    int32_t  status;
    uint32_t payload_len;
} x1e_npud_hdr_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t daemon_pid;
    uint32_t hmx_ready;
    uint32_t mhz;
    uint32_t vtcm_kb;
    uint32_t active_clients;
    uint32_t active_bufs;
} x1e_npud_hello_resp_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint64_t req_size;
    uint64_t aligned_size;
} x1e_npud_alloc_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t buf_id;
    uint32_t reserved;
    uint64_t aligned_size;
    uint64_t dsp_iova;
} x1e_npud_alloc_resp_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t buf_id;
    uint32_t reserved;
} x1e_npud_free_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t surface_id;
    uint32_t reserved;
    uint64_t size;
} x1e_npud_import_iosurf_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t surface_id;
    uint32_t is_write;
    uint64_t offset;
    uint64_t len;
} x1e_npud_surface_rw_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint64_t bytes_done;
    uint64_t surface_cap;
} x1e_npud_surface_rw_resp_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t uri_len;
    uint32_t err_cap;
} x1e_npud_mod_open_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t handle;
    uint32_t err_len;
} x1e_npud_mod_open_resp_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t handle;
} x1e_npud_mod_close_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    int32_t  enable;
    uint32_t nsp_level;
} x1e_npud_perf_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t handle;
    uint32_t sc;
    uint32_t timeout_ms;
    uint32_t n_args;
} x1e_npud_invoke_req_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t buf_id;
    uint32_t offset;
    uint32_t len;
    uint16_t is_inline_in;
    uint16_t is_inline_out;
} x1e_npud_arg_desc_t;

typedef struct __attribute__((packed, aligned(4))) {
    int32_t  dsp_ret;
    uint32_t out_inline_bytes;
} x1e_npud_invoke_resp_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t surface_id;
    uint32_t arg_idx;
    uint64_t size;          /* 0 = cross-process lookup size from kernel */
    uint64_t reject_if_ge;  /* !=0: abort batch with -EAGAIN if aligned_size >= reject_if_ge */
} x1e_npud_batch_surf_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t handle;
    uint32_t sc;
    uint32_t timeout_ms;
    uint32_t n_args;
    uint32_t n_surfs;
    uint32_t reserved;
} x1e_npud_batch_exec_req_t;

#define X1E_NPUD_MAX_CLIENT_STATS 16u

typedef struct __attribute__((packed, aligned(4))) {
    char     name[32];
    uint64_t invokes;
    uint64_t errors;
    uint64_t last_seen_sec;
} x1e_npud_client_stat_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t daemon_pid;
    uint32_t hmx_ready;
    uint32_t mhz;
    uint32_t vtcm_kb;
    uint32_t active_clients;
    uint32_t total_clients;
    uint32_t active_bufs;
    uint32_t n_client_stats;
    uint64_t uptime_sec;
    uint64_t total_invokes;
    uint64_t total_invoke_errs;
    uint64_t total_exec_graphs;
    uint64_t total_prepacks;
    uint64_t p50_us;
    uint64_t p95_us;
    uint64_t p99_us;
    uint64_t avg_us;
    uint64_t max_us;
    x1e_npud_client_stat_t clients[X1E_NPUD_MAX_CLIENT_STATS];
} x1e_npud_stats_resp_t;

#endif /* X1E_NPUD_PROTO_H */
