/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Clean-room policy, SCM allowlist, reserved memory exclusion, and mock-able
 * state machine for x1epil.efi (T12-A) and XNU DSP takeover mode (T12-B).
 *
 * Specifications read only (no GPL code copied):
 *   - Linux upstream 8ba94ea5c001 (DSP started pre-EL2; ADSP 0x1000/0x80 & CDSP 0x0c00 bypass)
 *   - Own clean-room headers: native-display/X1EAdspPas.h, native-cdsp/X1ECdspPas.h
 */
#ifndef X1EPIL_POLICY_H
#define X1EPIL_POLICY_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Actual Qualcomm TZ PAS service 0x02 command IDs (SIP owner 0x42000000).
 * Verified against QcomScm.h: INIT=0x01, MEM_SETUP=0x02, AUTH_RESET=0x05,
 * SHUTDOWN=0x06, IS_SUPPORTED=0x07. */
#define QCOM_SCM_PAS_INIT_IMAGE      0x42000201ULL
#define QCOM_SCM_PAS_MEM_SETUP       0x42000202ULL
#define QCOM_SCM_PAS_AUTH_AND_RESET  0x42000205ULL
#define QCOM_SCM_PAS_SHUTDOWN        0x42000206ULL
#define QCOM_SCM_PAS_IS_SUPPORTED    0x42000207ULL

#define X1EPIL_PAS_ADSP_FULL         1u
#define X1EPIL_PAS_ADSP_LITE         31u
#define X1EPIL_PAS_DTB_FULL          36u
#define X1EPIL_PAS_DTB_LITE          41u
#define X1EPIL_PAS_CDSP_FULL         18u

/* APPS SMMU stream IDs that MUST remain bypass (NOT translated by XNU page tables). */
#define X1EPIL_ADSP_SID              0x1000u
#define X1EPIL_ADSP_SID_MASK         0x0080u
#define X1EPIL_CDSP_SID              0x0c00u
#define X1EPIL_CDSP_PROCESS_SID_MIN  0x0c01u /* NPU user-process SIDs MUST stay translated! */

typedef struct {
    uint64_t base;
    uint64_t size;
    const char *name;
} x1epil_mem_range_t;

/* Fixed X1E80100 (Yoga Slim 7x 83ED) DSP & IPC reserved ranges (from own X1EAdspPas.h). */
static const x1epil_mem_range_t kX1eDspReservedRanges[] = {
    { 0x87E00000ULL, 0x03A00000ULL, "adspslpi" },
    { 0x8B800000ULL, 0x00080000ULL, "q6-adsp-dtb" },
    { 0x84B00000ULL, 0x00800000ULL, "adsp-rpc-remote-heap" },
    { 0x866C0000ULL, 0x00040000ULL, "adsp-boot-dtb" },
    { 0x86B00000ULL, 0x00C00000ULL, "adsp-boot" },
    { 0xFFE00000ULL, 0x00200000ULL, "smem" },
};

static inline bool x1epil_scm_allowed(uint64_t fn_id, uint32_t pas_id, bool enable_cdsp)
{
    switch (fn_id) {
    case QCOM_SCM_PAS_IS_SUPPORTED:
    case QCOM_SCM_PAS_INIT_IMAGE:
    case QCOM_SCM_PAS_MEM_SETUP:
    case QCOM_SCM_PAS_AUTH_AND_RESET:
    case QCOM_SCM_PAS_SHUTDOWN:
        break;
    default:
        return false;
    }
    if (pas_id == X1EPIL_PAS_ADSP_FULL || pas_id == X1EPIL_PAS_DTB_FULL ||
        pas_id == X1EPIL_PAS_ADSP_LITE || pas_id == X1EPIL_PAS_DTB_LITE) {
        return true;
    }
    if (enable_cdsp && pas_id == X1EPIL_PAS_CDSP_FULL) {
        return true;
    }
    return false;
}

static inline bool x1epil_sid_must_bypass(uint32_t sid)
{
    if ((sid & ~X1EPIL_ADSP_SID_MASK) == X1EPIL_ADSP_SID) return true;
    if (sid == X1EPIL_CDSP_SID) return true;
    return false;
}

static inline bool x1epil_ranges_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0 || b_size == 0) return false;
    uint64_t a_end = a_base + a_size;
    uint64_t b_end = b_base + b_size;
    if (a_end < a_base || b_end < b_base) return true;
    return a_base < b_end && b_base < a_end;
}

static inline size_t x1epil_exclude_reserved(
    uint64_t in_base,
    uint64_t in_size,
    const x1epil_mem_range_t *excl,
    size_t excl_count,
    x1epil_mem_range_t *out,
    size_t out_cap)
{
    if (out_cap == 0 || in_size == 0) return 0;
    size_t n = 1;
    out[0].base = in_base;
    out[0].size = in_size;
    out[0].name = "outside";
    for (size_t e = 0; e < excl_count; ++e) {
        uint64_t eb = excl[e].base, es = excl[e].size, ee = eb + es;
        if (es == 0) continue;
        size_t i = 0;
        while (i < n) {
            uint64_t ob = out[i].base, os = out[i].size, oe = ob + os;
            if (!x1epil_ranges_overlap(ob, os, eb, es)) {
                ++i;
                continue;
            }
            if (eb <= ob && ee >= oe) {
                /* fully covered */
                for (size_t j = i + 1; j < n; ++j) out[j - 1] = out[j];
                --n;
            } else if (eb <= ob) {
                out[i].base = ee;
                out[i].size = oe - ee;
                ++i;
            } else if (ee >= oe) {
                out[i].size = eb - ob;
                ++i;
            } else {
                /* split into two */
                if (n >= out_cap) return 0;
                for (size_t j = n; j > i + 1; --j) out[j] = out[j - 1];
                out[i].size = eb - ob;
                out[i + 1].base = ee;
                out[i + 1].size = oe - ee;
                out[i + 1].name = "outside";
                ++n;
                i += 2;
            }
        }
    }
    return n;
}

typedef enum {
    X1EPIL_OK = 0,
    X1EPIL_ERR_NO_FW = 1,
    X1EPIL_ERR_INIT_DTB = 2,
    X1EPIL_ERR_MEM_DTB = 3,
    X1EPIL_ERR_AUTH_DTB = 4,
    X1EPIL_ERR_INIT_ADSP = 5,
    X1EPIL_ERR_MEM_ADSP = 6,
    X1EPIL_ERR_AUTH_ADSP = 7,
    X1EPIL_ERR_TIMEOUT = 8,
} x1epil_status_t;

typedef struct {
    int (*scm_call)(void *ctx, uint64_t fn_id, uint32_t pas_id);
    int (*load_fw)(void *ctx, const char *name);
    int (*wait_ready)(void *ctx, uint32_t timeout_ms);
    void (*cache_flush)(void *ctx, uint64_t phys, uint64_t len);
    void *ctx;
} x1epil_ops_t;

/* Runs ADSP bring-up in EL1 before Secure Launch; NEVER halts boot on failure. */
static inline x1epil_status_t x1epil_start_adsp_best_effort(const x1epil_ops_t *ops)
{
    if (!ops || !ops->scm_call || !ops->load_fw || !ops->wait_ready || !ops->cache_flush)
        return X1EPIL_ERR_NO_FW;
    if (ops->load_fw(ops->ctx, "adsp-dtbs.elf") != 0 || ops->load_fw(ops->ctx, "qcadsp8380.mbn") != 0)
        return X1EPIL_ERR_NO_FW;
    ops->cache_flush(ops->ctx, 0x8B800000ULL, 0x00080000ULL);
    ops->cache_flush(ops->ctx, 0x87E00000ULL, 0x03A00000ULL);

    if (ops->scm_call(ops->ctx, QCOM_SCM_PAS_INIT_IMAGE, X1EPIL_PAS_DTB_FULL) != 0)
        return X1EPIL_ERR_INIT_DTB;
    if (ops->scm_call(ops->ctx, QCOM_SCM_PAS_MEM_SETUP, X1EPIL_PAS_DTB_FULL) != 0)
        return X1EPIL_ERR_MEM_DTB;
    if (ops->scm_call(ops->ctx, QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_DTB_FULL) != 0)
        return X1EPIL_ERR_AUTH_DTB;

    if (ops->scm_call(ops->ctx, QCOM_SCM_PAS_INIT_IMAGE, X1EPIL_PAS_ADSP_FULL) != 0)
        return X1EPIL_ERR_INIT_ADSP;
    if (ops->scm_call(ops->ctx, QCOM_SCM_PAS_MEM_SETUP, X1EPIL_PAS_ADSP_FULL) != 0)
        return X1EPIL_ERR_MEM_ADSP;
    if (ops->scm_call(ops->ctx, QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_ADSP_FULL) != 0)
        return X1EPIL_ERR_AUTH_ADSP;

    if (ops->wait_ready(ops->ctx, 3000u) != 0)
        return X1EPIL_ERR_TIMEOUT;
    return X1EPIL_OK;
}

#endif
