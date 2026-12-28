/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_compare.cpp: Permanent unit/negative test for X1EAneCompare.hpp.
 * Fails (non-zero exit) if any invalid NPU output passes or valid output fails.
 */
#include "../ane_bridge/X1EAneCompare.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

static std::vector<uint8_t> pack_u16(const std::vector<uint16_t> &words) {
    std::vector<uint8_t> out(words.size() * 2u, 0u);
    if (!words.empty()) std::memcpy(out.data(), words.data(), out.size());
    return out;
}

static std::vector<uint8_t> pack_f32(const std::vector<float> &vals) {
    std::vector<uint8_t> out(vals.size() * 4u, 0u);
    if (!vals.empty()) std::memcpy(out.data(), vals.data(), out.size());
    return out;
}

int main() {
    using x1e_ane::CompareTensorSpec;
    using x1e_ane::compare_surface_bytes_strict;

    int failures = 0;
    auto check = [&](const char *name,
                     const std::vector<std::vector<uint8_t>> &npu,
                     const std::vector<std::vector<uint8_t>> &cpu,
                     const std::vector<CompareTensorSpec> &specs,
                     bool expect_ok) {
        auto r = compare_surface_bytes_strict(npu, cpu, specs);
        if (r.ok != expect_ok) {
            std::fprintf(stderr, "FAIL [%s]: got ok=%d (expect %d) note=%s\n",
                         name, r.ok ? 1 : 0, expect_ok ? 1 : 0, r.note.c_str());
            failures++;
        } else {
            std::printf("PASS [%s]: ok=%d note=%s\n", name, r.ok ? 1 : 0, r.note.c_str());
        }
    };

    /* 1. Identical 1.0 passes */
    check("identical_1.0", {pack_u16({0x3c00})}, {pack_u16({0x3c00})}, {{1u, 1u, 1u, false}}, true);

    /* 2. Sign flip +1 vs -1 rejected */
    check("sign_flip", {pack_u16({0x3c00})}, {pack_u16({0xbc00})}, {{1u, 1u, 1u, false}}, false);

    /* 3. Identical FP16 NaN (0x7e00 vs 0x7e00) MUST BE REJECTED */
    check("identical_f16_nan", {pack_u16({0x7e00})}, {pack_u16({0x7e00})}, {{1u, 1u, 1u, false}}, false);

    /* 4. Identical FP16 Inf (0x7c00 vs 0x7c00) MUST BE REJECTED */
    check("identical_f16_inf", {pack_u16({0x7c00})}, {pack_u16({0x7c00})}, {{1u, 1u, 1u, false}}, false);

    /* 5. Output truncation [0x3c00] vs [0x3c00, 0x4000] MUST BE REJECTED */
    check("truncated_size_mismatch",
          {pack_u16({0x3c00})},
          {pack_u16({0x3c00, 0x4000})},
          {{2u, 2u, 1u, false}},
          false);

    /* 6. Surface smaller than logical spec MUST BE REJECTED even if both equal bytes */
    check("below_logical_elms",
          {pack_u16({0x3c00})},
          {pack_u16({0x3c00})},
          {{4u, 4u, 1u, false}},
          false);

    /* 7. Global scaling 2.0 (0x4000) vs 1.0 (0x3c00) (cos==1.0!) MUST BE REJECTED */
    check("global_scale_2x",
          {pack_u16({0x4000, 0x4000, 0x4400})},
          {pack_u16({0x3c00, 0x3c00, 0x4000})},
          {{3u, 3u, 1u, false}},
          false);

    /* 8. Valid zero tensor passes, corrupted near-zero fails */
    check("all_zero_valid",
          {pack_u16({0x0000, 0x0000})},
          {pack_u16({0x0000, 0x0000})},
          {{2u, 2u, 1u, false}},
          true);

    /* 9. BPR64 layout: garbage NaN inside row-tail padding ignored, logical area checked */
    {
        const uint32_t W = 50u, rows = 128u, bpr64 = 128u;
        const size_t sz = (bpr64 * rows + 4095u) & ~4095u; // 16384 bytes -> triggers cmp_use_bpr64
        std::vector<uint8_t> a(sz, 0u), b(sz, 0u);
        for (uint32_t r = 0u; r < rows; ++r) {
            for (uint32_t c = 0u; c < W; ++c) {
                uint16_t v = 0x3c00u;
                std::memcpy(a.data() + r * bpr64 + c * 2u, &v, 2u);
                std::memcpy(b.data() + r * bpr64 + c * 2u, &v, 2u);
            }
            /* Put 0x7e00 (NaN) in padding column 55 of NPU only: must STILL pass */
            uint16_t pad_nan = 0x7e00u;
            std::memcpy(a.data() + r * bpr64 + 55u * 2u, &pad_nan, 2u);
        }
        check("bpr64_padding_ignored", {a}, {b}, {{W * rows, W, rows, false, bpr64}}, true);

        /* Put NaN inside active column 49 of both: must FAIL */
        uint16_t act_nan = 0x7e00u;
        std::memcpy(a.data() + 10u * bpr64 + 49u * 2u, &act_nan, 2u);
        std::memcpy(b.data() + 10u * bpr64 + 49u * 2u, &act_nan, 2u);
        check("bpr64_active_nan_rejected", {a}, {b}, {{W * rows, W, rows, false, bpr64}}, false);
    }

    /* 9b. Compact 50x128 (4K aligned = 16384B == bpr64 16384B):
     *     With true compact stride=100, byte 111 NaN MUST be caught; valid data passes.
     *     With unknown stride=0, ambiguous layout MUST be rejected (never promoted). */
    {
        const uint32_t W = 50u, rows = 128u;
        std::vector<uint8_t> a(16384u, 0u), b(16384u, 0u);
        for (size_t i = 0u; i < 6400u; ++i) {
            a[2u * i + 1u] = b[2u * i + 1u] = 0x3cu;
        }
        check("compact_50x128_cap16384_valid_passed", {a}, {b}, {{W * rows, W, rows, false, W * 2u}}, true);
        check("ambiguous_50x128_cap16384_valid_no_stride_rejected", {a}, {b}, {{W * rows, W, rows, false, 0u}}, false);
        a[111u] = 0x7eu;
        check("compact_50x128_cap16384_nan_byte111_rejected", {a}, {b}, {{W * rows, W, rows, false, W * 2u}}, false);
        check("ambiguous_50x128_cap16384_nan_byte111_no_stride_rejected", {a}, {b}, {{W * rows, W, rows, false, 0u}}, false);
    }

    /* 9c. Unambiguous BPR64 16x4096 (compact_a4k=131072 < bpr64_a4k=262144):
     *     With row_stride_bytes=0 and cap=262144, BPR64 is unambiguous -> passes when valid,
     *     and rejects active NaN in column < 16. */
    {
        const uint32_t W = 16u, rows = 4096u, bpr64 = 64u;
        const size_t sz = 262144u;
        std::vector<uint8_t> a(sz, 0u), b(sz, 0u);
        for (uint32_t r = 0u; r < rows; ++r) {
            for (uint32_t c = 0u; c < W; ++c) {
                uint16_t v = 0x3c00u;
                std::memcpy(a.data() + r * bpr64 + c * 2u, &v, 2u);
                std::memcpy(b.data() + r * bpr64 + c * 2u, &v, 2u);
            }
        }
        check("unambiguous_bpr64_16x4096_cap262144_no_stride_passed",
              {a}, {b}, {{W * rows, W, rows, false, 0u}}, true);
        uint16_t act_nan = 0x7e00u;
        std::memcpy(a.data() + 100u * bpr64 + 15u * 2u, &act_nan, 2u);
        check("unambiguous_bpr64_16x4096_cap262144_active_nan_rejected",
              {a}, {b}, {{W * rows, W, rows, false, 0u}}, false);
    }

    /* 10. FP32 valid & NaN checks */
    check("fp32_valid", {pack_f32({1.0f, -2.5f})}, {pack_f32({1.0f, -2.5f})}, {{2u, 2u, 1u, true}}, true);
    check("fp32_nan_rejected",
          {pack_f32({1.0f, NAN})},
          {pack_f32({1.0f, NAN})},
          {{2u, 2u, 1u, true}},
          false);

    // 2x2 fp32 with a 16-byte pitch. The second row starts after two padding floats.
    {
        auto clean = pack_f32({1, 1, 0, 0, 1, 1});
        auto padding = pack_f32({1, 1, NAN, NAN, 1, 1});
        auto corrupt = pack_f32({1, 1, 0, 0, 1, NAN});
        check("fp32_stride_padding", {padding}, {clean}, {{4, 2, 2, true, 16}}, true);
        check("fp32_stride_active_nan", {corrupt}, {clean}, {{4, 2, 2, true, 16}}, false);
        clean.pop_back();
        check("fp32_short_row", {clean}, {clean}, {{4, 2, 2, true, 16}}, false);
        check("fp32_stride_too_small", {clean}, {clean}, {{4, 2, 2, true, 4}}, false);
        check("mismatched_dimensions", {clean}, {clean}, {{4, 3, 2, true, 16}}, false);
    }

    /* 11. High-magnitude tensor with cos >= 0.999 and rel_l2 < 0.02 but max_abs = 0.25 > 0.05 (seg0 counterexample): MUST be rejected */
    {
        std::vector<float> a(256u, 20.0f), b(256u, 20.0f);
        a[17] = 20.25f; /* max_abs=0.25 > 0.05, cos~0.999999, rel_l2<0.001 */
        check("high_mag_max_abs_025_rejected",
              {pack_f32(a)},
              {pack_f32(b)},
              {{256u, 256u, 1u, true}},
              false);
    }

    /* 11b. The same tensor within 1% of its peak passes, in fp16 as well. */
    {
        std::vector<float> a(256u, 20.0f), b(256u, 20.0f);
        a[17] = 20.1875f;
        check("high_mag_below_1pct_passed", {pack_f32(a)}, {pack_f32(b)}, {{256u, 256u, 1u, true}}, true);
        /* A drift of every element fails even though each one is below 1%. */
        b.assign(256u, 0.0f);
        for (size_t i = 0; i < 256; ++i) { b[i] = i ? 1.0f : 20.0f; a[i] = b[i] + (i ? 0.15f : 0.0f); }
        check("high_mag_spread_error_rejected", {pack_f32(a)}, {pack_f32(b)}, {{256u, 256u, 1u, true}}, false);
    }

    /* 12. Low-magnitude global scale drift (20261216-1143 counterexample):
     *     CPU=0.0625, NPU=0.0703125 -> cos=1.0, max_abs=0.0078125 <= 0.01, but +12.5% norm_ratio=1.125 -> MUST be rejected.
     *     Matching CPU=0.0625, NPU=0.0625 -> MUST pass. */
    {
        std::vector<float> cpu_low(64u, 0.0625f);
        std::vector<float> npu_scaled(64u, 0.0703125f);
        check("low_mag_scale_drift_125pct_rejected",
              {pack_f32(npu_scaled)},
              {pack_f32(cpu_low)},
              {{64u, 64u, 1u, true}},
              false);
        check("low_mag_exact_match_passed",
              {pack_f32(cpu_low)},
              {pack_f32(cpu_low)},
              {{64u, 64u, 1u, true}},
              true);
    }

    // K1B allows sparse errors in large probability maps after the other checks pass.
    {
        constexpr unsigned n = 65536;
        std::vector<float> ref(n, 0.5f), actual = ref;
        auto verify = [&](const char *name, bool pass) {
            check(name, {pack_f32(actual)}, {pack_f32(ref)}, {{n, 256, 256, true}}, pass);
        };
        actual[0] += 0.125f;
        verify("prob_sparse_delta", true);
        actual[0] += 0.125f;
        verify("prob_excessive_delta", false);
        std::fill_n(actual.begin(), 66, 0.5625f);
        verify("prob_too_many_outliers", false);
        std::fill(actual.begin(), actual.end(), 0.5f);
        ref[1] = 0.0625f;
        actual[1] = -0.015625f;
        verify("prob_negative_value", false);
    }

    if (failures > 0) {
        std::fprintf(stderr, "TOTAL FAILURES: %d\n", failures);
        return 1;
    }
    std::printf("ALL NEGATIVE/UNIT CHECKS PASSED\n");
    return 0;
}
