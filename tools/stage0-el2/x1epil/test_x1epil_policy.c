/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "x1epil_policy.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int fail_step;
    int step;
    int flushes;
    int scms;
} mock_ctx_t;

static int mock_load(void *c, const char *n) {
    (void)n;
    mock_ctx_t *m = (mock_ctx_t *)c;
    return (++m->step == m->fail_step) ? -1 : 0;
}
static int mock_scm(void *c, uint64_t fn, uint32_t pas) {
    mock_ctx_t *m = (mock_ctx_t *)c;
    assert(x1epil_scm_allowed(fn, pas, false));
    m->scms++;
    return (++m->step == m->fail_step) ? -1 : 0;
}
static int mock_wait(void *c, uint32_t tmo) {
    mock_ctx_t *m = (mock_ctx_t *)c;
    assert(tmo > 0 && tmo <= 5000u);
    return (++m->step == m->fail_step) ? -1 : 0;
}
static void mock_flush(void *c, uint64_t pa, uint64_t len) {
    (void)pa; (void)len;
    ((mock_ctx_t *)c)->flushes++;
}

int main(void) {
    /* 1. SCM allowlist */
    assert(x1epil_scm_allowed(QCOM_SCM_PAS_INIT_IMAGE, X1EPIL_PAS_ADSP_FULL, false));
    assert(x1epil_scm_allowed(QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_DTB_FULL, false));
    assert(!x1epil_scm_allowed(QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_CDSP_FULL, false));
    assert(x1epil_scm_allowed(QCOM_SCM_PAS_AUTH_AND_RESET, X1EPIL_PAS_CDSP_FULL, true));
    assert(!x1epil_scm_allowed(0x84000002ULL /* CPU_OFF */, 0, true));
    assert(!x1epil_scm_allowed(0x42000C1BULL /* CP_SMMU_APERTURE */, 1, true));

    /* 2. SMMU bypass vs translated isolation (T12-B + T14) */
    assert(x1epil_sid_must_bypass(0x1000u));
    assert(x1epil_sid_must_bypass(0x1080u));
    assert(x1epil_sid_must_bypass(0x0c00u));
    assert(!x1epil_sid_must_bypass(0x0c01u));
    assert(!x1epil_sid_must_bypass(0x0c02u));
    assert(!x1epil_sid_must_bypass(0x1420u));

    /* 3. Outside 30 GiB exclusion never overlaps DSP reserved ranges */
    x1epil_mem_range_t out[32];
    size_t n = x1epil_exclude_reserved(0x80000000ULL, 0x780000000ULL /* 30 GiB */,
                                       kX1eDspReservedRanges,
                                       sizeof(kX1eDspReservedRanges) / sizeof(kX1eDspReservedRanges[0]),
                                       out, 32);
    assert(n > 1);
    for (size_t i = 0; i < n; ++i) {
        for (size_t e = 0; e < sizeof(kX1eDspReservedRanges) / sizeof(kX1eDspReservedRanges[0]); ++e) {
            assert(!x1epil_ranges_overlap(out[i].base, out[i].size,
                                          kX1eDspReservedRanges[e].base, kX1eDspReservedRanges[e].size));
        }
    }

    /* 4. Every step fails once -> returns non-fatal error without hanging, flushes happen before SCM */
    for (int fail = 1; fail <= 9; ++fail) {
        mock_ctx_t m = { .fail_step = fail };
        x1epil_ops_t ops = { mock_scm, mock_load, mock_wait, mock_flush, &m };
        x1epil_status_t st = x1epil_start_adsp_best_effort(&ops);
        assert(st != X1EPIL_OK);
        if (fail >= 3) assert(m.flushes == 2);
    }
    mock_ctx_t ok = { .fail_step = 0 };
    x1epil_ops_t ops = { mock_scm, mock_load, mock_wait, mock_flush, &ok };
    assert(x1epil_start_adsp_best_effort(&ops) == X1EPIL_OK && ok.flushes == 2 && ok.scms == 6);
    puts("PASS: x1epil_policy (SCM allowlist, SID bypass vs 0xc01+, 30 GiB DSP exclusion, step-failure fallback)");
    return 0;
}
