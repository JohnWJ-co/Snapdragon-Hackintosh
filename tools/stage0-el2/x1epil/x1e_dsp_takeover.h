/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * T12-B / T14 offline clean-room policy header:
 *   - XNU ADSP/CDSP takeover mode (zero SMC, zero reset, no firmware load)
 *   - APPS SMMU stream policy:
 *       ADSP (0x1000 mask 0x0080)  -> BYPASS (matches Linux 8ba94ea5c001)
 *       CDSP root (0x0c00)         -> BYPASS
 *       CDSP process (0x0c01+)     -> TRANSLATE (MUST stay isolated for NPU!)
 *   - Required CDSP power retention flag check (x1e_cdsp_keep == 2)
 */
#ifndef X1E_DSP_TAKEOVER_H
#define X1E_DSP_TAKEOVER_H

#include <stdint.h>
#include <stdbool.h>
#include "x1epil_policy.h"

typedef enum {
    X1E_SMMU_MODE_BYPASS    = 0,
    X1E_SMMU_MODE_TRANSLATE = 1,
    X1E_SMMU_MODE_FAULT     = 2,
} x1e_smmu_sid_mode_t;

typedef struct {
    bool is_el2_monitor;
    bool pre_el2_started;
    bool allow_smc;
    bool allow_fw_load;
    bool allow_reset;
    uint32_t cdsp_keep;
} x1e_dsp_takeover_cfg_t;

static inline x1e_smmu_sid_mode_t x1e_dsp_smmu_policy(uint32_t sid)
{
    /* ADSP 0x1000 (mask 0x0080) covers 0x1000 and 0x1080. */
    if ((sid & ~X1EPIL_ADSP_SID_MASK) == X1EPIL_ADSP_SID) {
        return X1E_SMMU_MODE_BYPASS;
    }
    /* CDSP firmware root stream ID 0x0c00 stays bypass after pre-EL2 start. */
    if (sid == X1EPIL_CDSP_SID) {
        return X1E_SMMU_MODE_BYPASS;
    }
    /* CDSP/NPU user-process stream IDs (0x0c01..0x0cff) MUST stay translated! */
    if (sid >= X1EPIL_CDSP_PROCESS_SID_MIN && sid <= 0x0cffu) {
        return X1E_SMMU_MODE_TRANSLATE;
    }
    return X1E_SMMU_MODE_TRANSLATE;
}

static inline bool x1e_dsp_takeover_valid(const x1e_dsp_takeover_cfg_t *cfg)
{
    if (!cfg) return false;
    if (cfg->is_el2_monitor) {
        if (!cfg->pre_el2_started) return false;
        /* In EL2 takeover mode: strictly zero SMC, zero reset, no firmware load. */
        if (cfg->allow_smc || cfg->allow_fw_load || cfg->allow_reset) return false;
    }
    return true;
}

static inline bool x1e_cdsp_keep_safe_for_vpu(uint32_t cdsp_keep)
{
    /* Mainline lesson: dropping CDSP power kills hardware video decode after ~60s. */
    return cdsp_keep == 2u;
}

#endif
