/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "x1e_dsp_takeover.h"

int main(void)
{
    /* 1. SMMU stream policy: ADSP 0x1000/0x1080 & CDSP 0x0c00 bypass; 0x0c01+ translated */
    assert(x1e_dsp_smmu_policy(0x1000u) == X1E_SMMU_MODE_BYPASS);
    assert(x1e_dsp_smmu_policy(0x1080u) == X1E_SMMU_MODE_BYPASS);
    assert(x1e_dsp_smmu_policy(0x0c00u) == X1E_SMMU_MODE_BYPASS);
    for (uint32_t s = 0x0c01u; s <= 0x0cffu; ++s) {
        assert(x1e_dsp_smmu_policy(s) == X1E_SMMU_MODE_TRANSLATE);
    }
    /* Non-DSP SIDs remain translated */
    assert(x1e_dsp_smmu_policy(0x0000u) == X1E_SMMU_MODE_TRANSLATE);
    assert(x1e_dsp_smmu_policy(0x0123u) == X1E_SMMU_MODE_TRANSLATE);

    /* 2. EL2 takeover strictly forbids SMC / reset / fw load */
    x1e_dsp_takeover_cfg_t good = { true, true, false, false, false, 2u };
    assert(x1e_dsp_takeover_valid(&good));

    x1e_dsp_takeover_cfg_t bad_smc = good; bad_smc.allow_smc = true;
    assert(!x1e_dsp_takeover_valid(&bad_smc));
    x1e_dsp_takeover_cfg_t bad_fw = good; bad_fw.allow_fw_load = true;
    assert(!x1e_dsp_takeover_valid(&bad_fw));
    x1e_dsp_takeover_cfg_t bad_rst = good; bad_rst.allow_reset = true;
    assert(!x1e_dsp_takeover_valid(&bad_rst));
    x1e_dsp_takeover_cfg_t bad_pre = good; bad_pre.pre_el2_started = false;
    assert(!x1e_dsp_takeover_valid(&bad_pre));

    /* 3. CDSP power retention flag check (T14) */
    assert(!x1e_cdsp_keep_safe_for_vpu(0u));
    assert(!x1e_cdsp_keep_safe_for_vpu(1u));
    assert(x1e_cdsp_keep_safe_for_vpu(2u));

    /* 4. 30 GiB outside memory exclusion has zero overlap with all 6 DSP reserved ranges */
    x1epil_mem_range_t out[16];
    size_t n = x1epil_exclude_reserved(0x80000000ULL, 0x780000000ULL,
        kX1eDspReservedRanges, sizeof(kX1eDspReservedRanges) / sizeof(kX1eDspReservedRanges[0]),
        out, 16);
    assert(n > 0);
    for (size_t i = 0; i < n; ++i) {
        for (size_t e = 0; e < sizeof(kX1eDspReservedRanges) / sizeof(kX1eDspReservedRanges[0]); ++e) {
            assert(!x1epil_ranges_overlap(out[i].base, out[i].size,
                kX1eDspReservedRanges[e].base, kX1eDspReservedRanges[e].size));
        }
    }
    /* Verify QCOM_SCM_PAS_IS_SUPPORTED is exact 0x42000207ULL */
    assert(QCOM_SCM_PAS_IS_SUPPORTED == 0x42000207ULL);
    assert(x1epil_scm_allowed(QCOM_SCM_PAS_IS_SUPPORTED, X1EPIL_PAS_ADSP_FULL, false));
    assert(!x1epil_scm_allowed(0x42000208ULL, X1EPIL_PAS_ADSP_FULL, false));
    assert(!x1epil_scm_allowed(QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_CDSP_FULL, false));
    assert(x1epil_scm_allowed(QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_CDSP_FULL, true));

    puts("PASS: x1e_dsp_takeover (SMMU 0x1000/0x0c00 bypass vs 0x0c01+ translate, zero-SMC takeover, x1e_cdsp_keep=2, 30GiB exclusion)");
    return 0;
}
