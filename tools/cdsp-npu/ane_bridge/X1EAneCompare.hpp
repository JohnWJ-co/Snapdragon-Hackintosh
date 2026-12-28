/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAneCompare.hpp: Strict DualProbe output surface comparator shared between
 * x1e-aned runtime verification and standalone offline negative tests.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace x1e_ane {

struct CompareTensorSpec {
    uint32_t elms = 0u;
    uint32_t logical_w = 0u;
    uint32_t logical_rows = 0u;
    bool is_f32 = false;
    uint32_t row_stride_bytes = 0u; /* 0 = unknown; >0 = caller-supplied true row stride in bytes */
};

struct CompareSummary {
    bool ok = false;
    double min_cos = 1.0;
    double worst_max_abs = 0.0;
    double worst_rel_l2 = 0.0;
    double worst_norm_ratio = 1.0;
    size_t worst_tensor = 0u;
    size_t worst_elem = 0u;
    std::string note;
};

static inline float cmp_f16_bits_to_f32(uint16_t h) {
    uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t f32 = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            f32 = sign;
        } else {
            int shift = 0;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                shift++;
            }
            mant &= 0x03FFu;
            uint32_t e = static_cast<uint32_t>(127 - 14 - shift);
            f32 = sign | (e << 23) | (mant << 13);
        }
    } else if (exp == 0x1Fu) {
        f32 = sign | 0x7F800000u | (mant << 13);
    } else {
        uint32_t e = exp + (127u - 15u);
        f32 = sign | (e << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f32, sizeof(out));
    return out;
}

static inline CompareSummary compare_surface_bytes_strict(
    const std::vector<std::vector<uint8_t>> &npu_raw,
    const std::vector<std::vector<uint8_t>> &cpu_raw,
    const std::vector<CompareTensorSpec> &specs,
    bool allow_whitelisted_hdr = false) {
    CompareSummary res;
    if (npu_raw.size() != cpu_raw.size() || npu_raw.size() != specs.size() || specs.empty()) {
        res.ok = false;
        res.min_cos = 0.0;
        res.note = "output count mismatch";
        return res;
    }

    for (size_t j = 0u; j < specs.size(); ++j) {
        const auto &sp = specs[j];
        const auto &nr = npu_raw[j];
        const auto &cr = cpu_raw[j];
        if (nr.size() != cr.size()) {
            res.ok = false;
            res.min_cos = 0.0;
            res.worst_tensor = j;
            res.note = "output byte size mismatch out=" + std::to_string(j) +
                       " npu=" + std::to_string(nr.size()) + " cpu=" + std::to_string(cr.size());
            return res;
        }
        if (sp.elms == 0u) {
            res.ok = false;
            res.min_cos = 0.0;
            res.worst_tensor = j;
            res.note = "empty logical spec out=" + std::to_string(j);
            return res;
        }
        const size_t esz = sp.is_f32 ? 4u : 2u;
        const bool has_shape = sp.logical_rows || sp.logical_w;
        if (has_shape && static_cast<uint64_t>(sp.logical_w) * sp.logical_rows != sp.elms) {
            res.min_cos = 0.0;
            res.worst_tensor = j;
            res.note = "invalid dimensions out=" + std::to_string(j);
            return res;
        }
        const size_t rows = has_shape ? sp.logical_rows : 1u;
        const size_t width = has_shape ? sp.logical_w : sp.elms;
        const size_t row_bytes = width * esz;
        size_t row_stride = sp.row_stride_bytes ? sp.row_stride_bytes : row_bytes;
        if (row_stride < row_bytes || row_stride % esz) {
            res.min_cos = 0.0;
            res.worst_tensor = j;
            res.note = "invalid row_stride_bytes out=" + std::to_string(j);
            return res;
        }
        if (!sp.row_stride_bytes && !sp.is_f32 && rows > 1 && row_bytes % 64) {
            const size_t padded = (row_bytes + 63) & ~size_t(63);
            const size_t padded_cap = (padded * rows + 4095) & ~size_t(4095);
            const size_t compact_cap = (row_bytes * rows + 4095) & ~size_t(4095);
            if (cr.size() == padded_cap && padded_cap > compact_cap) {
                row_stride = padded;
            } else if (cr.size() >= (rows - 1) * padded + row_bytes) {
                res.min_cos = 0.0;
                res.worst_tensor = j;
                res.note = "ambiguous row stride out=" + std::to_string(j);
                return res;
            }
        }
        const size_t min_bytes = (rows - 1) * row_stride + row_bytes;
        if (cr.size() < min_bytes) {
            res.ok = false;
            res.min_cos = 0.0;
            res.worst_tensor = j;
            res.note = "truncated surface out=" + std::to_string(j) +
                       " got=" + std::to_string(cr.size()) + " need=" + std::to_string(min_bytes);
            return res;
        }

        double dot = 0.0, na = 0.0, nb = 0.0, err2 = 0.0, max_abs = 0.0, peak = 0.0;
        double min_a = 1e300, min_b = 1e300;
        size_t worst_i = 0u, over_005 = 0u;

        auto accumulate_elem = [&](size_t idx, double a, double b) -> bool {
            if (!std::isfinite(a) || !std::isfinite(b)) {
                res.ok = false;
                res.min_cos = 0.0;
                res.worst_tensor = j;
                res.worst_elem = idx;
                res.note = "non-finite value out=" + std::to_string(j) + " idx=" + std::to_string(idx);
                return false;
            }
            dot += a * b;
            na += a * a;
            nb += b * b;
            if (a < min_a) min_a = a;
            if (b < min_b) min_b = b;
            double d = std::fabs(a - b);
            if (d > 0.05) ++over_005;
            err2 += d * d;
            if (d > max_abs) {
                max_abs = d;
                worst_i = idx;
            }
            peak = std::max(peak, std::fabs(b));
            return true;
        };

        for (size_t r = 0; r < rows; ++r) {
            const size_t start = r * row_stride;
            for (size_t c = 0; c < width; ++c) {
                const size_t idx = r * width + c;
                const size_t offset = start + c * esz;
                if (sp.is_f32) {
                    float a, b;
                    std::memcpy(&a, nr.data() + offset, sizeof(a));
                    std::memcpy(&b, cr.data() + offset, sizeof(b));
                    if (!accumulate_elem(idx, a, b)) return res;
                } else {
                    uint16_t a, b;
                    std::memcpy(&a, nr.data() + offset, sizeof(a));
                    std::memcpy(&b, cr.data() + offset, sizeof(b));
                    if (!accumulate_elem(idx, cmp_f16_bits_to_f32(a), cmp_f16_bits_to_f32(b))) return res;
                }
            }
        }

        const double norm_a = std::sqrt(na);
        const double norm_b = std::sqrt(nb);
        const double norm_ratio = (norm_b > 1e-12) ? (norm_a / norm_b) : ((norm_a <= 1e-3) ? 1.0 : 999.0);
        const double rel_l2 = (norm_b > 1e-12) ? (std::sqrt(err2) / norm_b) : max_abs;
        const double cos_v = (na < 1e-12 && nb < 1e-12) ? ((max_abs <= 1e-3) ? 1.0 : 0.0)
                                                        : (dot / (norm_a * norm_b + 1e-18));

        if (cos_v < res.min_cos) {
            res.min_cos = cos_v;
            res.worst_tensor = j;
            res.worst_elem = worst_i;
        }
        if (max_abs > res.worst_max_abs) res.worst_max_abs = max_abs;
        if (rel_l2 > res.worst_rel_l2) res.worst_rel_l2 = rel_l2;
        if (std::fabs(norm_ratio - 1.0) > std::fabs(res.worst_norm_ratio - 1.0)) {
            res.worst_norm_ratio = norm_ratio;
        }

        bool pass = false;
        if (na < 1e-12 && nb < 1e-12) {
            pass = (max_abs <= 1e-3);
        } else if (peak < 0.05) {
            pass = (max_abs <= 0.01);
        } else {
            const bool scale_ok = (norm_ratio >= 0.95 && norm_ratio <= 1.05);
            const bool strict_acc = (cos_v >= 0.999 && max_abs <= 0.05);
            /* Preserved MIL runtime heatmaps with small peak (e.g. cr_td out=1/5) */
            const bool low_mag_compat = (peak < 0.15 && cos_v > 0.99 && max_abs <= 0.01);
            const bool sparse_compat = (peak <= 2.5 && cos_v > 0.99 && max_abs <= 0.02 * peak && rel_l2 <= 0.05);
            const bool hdr_compat = (allow_whitelisted_hdr && peak > 2.5 && cos_v >= 0.999 && rel_l2 <= 0.03 && max_abs <= 0.02 * peak);
            /* fp16 steps grow with the value: near 39 they are 1/32, so a fixed 0.05 leaves no room. */
            const bool large_acc = (cos_v >= 0.9999 && rel_l2 <= 0.01 && max_abs <= 0.01 * peak);
            const double over_005_ratio = static_cast<double>(over_005) / static_cast<double>(sp.elms);
            const bool prob_compat = (sp.elms >= 65536u &&
                                      min_a >= -1e-3 && min_b >= -1e-3 && peak <= 1.01 &&
                                      norm_ratio >= 0.98 && norm_ratio <= 1.02 &&
                                      cos_v >= 0.9999 && rel_l2 <= 0.01 &&
                                      max_abs <= 0.20 && over_005_ratio < 0.001);
            pass = scale_ok && (strict_acc || large_acc || low_mag_compat || sparse_compat || hdr_compat || prob_compat);
        }

        if (!pass) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "mismatch out=%zu idx=%zu cos=%.6f max_abs=%.6f rel_l2=%.6f norm_ratio=%.4f peak=%.6f",
                          j, worst_i, cos_v, max_abs, rel_l2, norm_ratio, peak);
            res.ok = false;
            res.note = buf;
            return res;
        }
    }

    res.ok = true;
    res.note = "ok";
    return res;
}

} // namespace x1e_ane
