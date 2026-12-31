/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * npu_hmx_ops.h: Hexagon v73 HMX FP16/INT8 GEMM, Conv2D, Vectorized DWConv3x3,
 * elementwise/norm/pooling/resize/transpose, and 8 MB VTCM graph bytecode engine.
 *
 * Clean-room design referencing MIT-licensed patterns from:
 *   - ggml-hexagon (llama.cpp) / htp-ops-lib: Copyright (c) 2024-2026 The ggml authors (MIT License)
 *     (5-stage vshuff HMX 32x32 tile packing, W8A8 v73 bias bank & cvt sequence).
 */
#ifndef X1E_NPU_HMX_OPS_H
#define X1E_NPU_HMX_OPS_H

#include <hexagon_types.h>
#include <hvx_hexagon_protos.h>
#include <stdint.h>
#include <stddef.h>
#include "npu_hmx.h"
#include "x1e_npu.h"

extern int qurt_hvx_lock(int lock_mode);
extern int qurt_hvx_unlock(void);
__attribute__((weak)) extern int compute_resource_hmx_lock2(uint32_t rctx, uint32_t mode);
__attribute__((weak)) extern int compute_resource_hmx_unlock2(uint32_t rctx, uint32_t mode);
__attribute__((weak)) extern int compute_resource_hmx_lock(uint32_t rctx);
__attribute__((weak)) extern int compute_resource_hmx_unlock(uint32_t rctx);

static uint32_t g_x1e_hmx_rctx = 0u;
static uint32_t g_x1e_hmx_held = 0u;
static uint32_t g_x1e_hvx_held = 0u;

static inline int x1e_hvx_lock_scoped(void) { return g_x1e_hvx_held ? -1 : qurt_hvx_lock(1); }
static inline void x1e_hvx_unlock_scoped(int lrc) { if (lrc == 0 && !g_x1e_hvx_held) (void)qurt_hvx_unlock(); }

static inline int x1e_hmx_hw_lock_scoped(void) {
    if (!g_x1e_hmx_rctx) return -1;
    if (compute_resource_hmx_lock2) return compute_resource_hmx_lock2(g_x1e_hmx_rctx, 1u);
    if (compute_resource_hmx_lock)  return compute_resource_hmx_lock(g_x1e_hmx_rctx);
    return -1;
}
static inline void x1e_hmx_hw_unlock_scoped(int mlrc) {
    if (mlrc == 0 && g_x1e_hmx_rctx) {
        if (compute_resource_hmx_unlock2) (void)compute_resource_hmx_unlock2(g_x1e_hmx_rctx, 1u);
        else if (compute_resource_hmx_unlock) (void)compute_resource_hmx_unlock(g_x1e_hmx_rctx);
    }
}

/* One mxmem packet must not read across a 4 MiB VTCM bank. The hardware raises
 * a bus error, the user PD dies and the next RPCs never return. VTCM is only
 * requested with 2 MiB pages, so split at every 2 MiB of virtual address. The
 * accumulator is kept between packets. Tiles are aligned to their own size and
 * never straddle a boundary themselves.
 * Same limit in MIT ggml-hexagon (llama.cpp 76c53ab). */
#define X1E_HMX_BANK_BYTES (2u * 1024u * 1024u)
static inline uint32_t hmx_packet_tiles(const void *act, uint32_t act_tile, const void *wt, uint32_t wt_tile,
                                        uint32_t n_tiles) {
    const uint32_t act_room = (X1E_HMX_BANK_BYTES - ((uint32_t)(uintptr_t)act & (X1E_HMX_BANK_BYTES - 1u))) / act_tile;
    const uint32_t wt_room = (X1E_HMX_BANK_BYTES - ((uint32_t)(uintptr_t)wt & (X1E_HMX_BANK_BYTES - 1u))) / wt_tile;
    uint32_t n = (n_tiles < 32u) ? n_tiles : 32u;
    if (n > act_room) n = act_room;
    if (n > wt_room) n = wt_room;
    return n ? n : 1u;
}

/* acc += act . wt over n_tiles consecutive FP16 tiles (2 KiB each). */
static inline void hmx_mac_tiles_f16(const uint8_t *act, const uint8_t *wt, uint32_t n_tiles) {
    while (n_tiles) {
        const uint32_t n = hmx_packet_tiles(act, 2048u, wt, 2048u, n_tiles);
        hmx_load_mpy_deep_f16(act, wt, n * 2048u - 1u);
        act += (size_t)n * 2048u;
        wt += (size_t)n * 2048u;
        n_tiles -= n;
    }
}

/* Same for U8 activation tiles (2 KiB) and S8 weight tiles (1 KiB). */
static inline void hmx_mac_tiles_u8_s8(const uint8_t *act, const uint8_t *wt, uint32_t n_tiles) {
    while (n_tiles) {
        const uint32_t n = hmx_packet_tiles(act, 2048u, wt, 1024u, n_tiles);
        hmx_load_mpy_deep_u8_s8_sm(act, n * 2048u - 1u, wt, n * 1024u - 1u);
        act += (size_t)n * 2048u;
        wt += (size_t)n * 1024u;
        n_tiles -= n;
    }
}

#define X1E_VTCM_SCRATCH_BASE_OFF  4096u              /* 4KB..1.5MB scratch; 0..4KB scales */
#define X1E_VTCM_ARENA_BASE_OFF    (1536u * 1024u)    /* 1.5MB..end (~6.5MB) tensor arena */
#define X1E_HMX_TILE_ELMS          1024u
#define X1E_HMX_TILE_BYTES         2048u

static inline void x1e_l2fetch_linear(const void *addr, size_t bytes) {
    if (!addr || bytes < 256u) return;
    uint32_t w = (bytes > 16384u) ? 16384u : (uint32_t)bytes;
    uint32_t h = (uint32_t)((bytes + w - 1u) / w);
    uint64_t ctrl = Q6_P_combine_RR(w, Q6_R_combine_RlRl(w, h));
    Q6_l2fetch_AP((void *)addr, ctrl);
}

static inline HVX_Vector qf32_even_odd_to_f16(HVX_Vector acc_even_qf32, HVX_Vector acc_odd_qf32);

static inline uint32_t x1e_f32_to_u32(float v) {
    uint32_t u;
    __builtin_memcpy(&u, &v, 4u);
    return u;
}

/* Vectorized 32-lane IEEE fp32 exp(x) using HVX qf32/sf and IEEE-754 magic rounding */
static inline HVX_Vector x1e_hvx_exp_sf(HVX_Vector x) {
    const HVX_Vector v_hi = Q6_V_vsplat_R(x1e_f32_to_u32(80.0f));
    const HVX_Vector v_lo = Q6_V_vsplat_R(x1e_f32_to_u32(-80.0f));
    x = Q6_Vsf_vmin_VsfVsf(x, v_hi);
    x = Q6_Vsf_vmax_VsfVsf(x, v_lo);

    const HVX_Vector v_log2e = Q6_V_vsplat_R(x1e_f32_to_u32(1.44269504089f));
    const HVX_Vector v_magic = Q6_V_vsplat_R(x1e_f32_to_u32(12582912.0f)); /* 1.5 * 2^23 */
    const HVX_Vector v_ln2hi = Q6_V_vsplat_R(x1e_f32_to_u32(0.693359375f));
    const HVX_Vector v_ln2lo = Q6_V_vsplat_R(x1e_f32_to_u32(-2.12194440e-4f));
    const HVX_Vector v_c5 = Q6_V_vsplat_R(x1e_f32_to_u32(0.00833333f));
    const HVX_Vector v_c4 = Q6_V_vsplat_R(x1e_f32_to_u32(0.04166667f));
    const HVX_Vector v_c3 = Q6_V_vsplat_R(x1e_f32_to_u32(0.16666667f));
    const HVX_Vector v_c2 = Q6_V_vsplat_R(x1e_f32_to_u32(0.5f));
    const HVX_Vector v_1  = Q6_V_vsplat_R(x1e_f32_to_u32(1.0f));

    HVX_Vector fx = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, v_log2e));
    HVX_Vector km = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(fx, v_magic));
    HVX_Vector kf = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(km, v_magic));
    HVX_Vector k_i32 = Q6_Vw_vsub_VwVw(km, v_magic);

    HVX_Vector r = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(x, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(kf, v_ln2hi))));
    r = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(r, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(kf, v_ln2lo))));

    HVX_Vector p = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v_c4, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(r, v_c5))));
    p = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v_c3, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(r, p))));
    p = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v_c2, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(r, p))));
    p = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v_1,  Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(r, p))));
    p = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v_1,  Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(r, p))));
    return Q6_Vw_vadd_VwVw(p, Q6_Vw_vasl_VwR(k_i32, 23));
}

/* Four-way interleaved HVX expf so independent lanes overlap latency (adapted from Surface-X2). */
static inline void x1e_hvx_exp4_sf(HVX_Vector *x) {
    const HVX_Vector hi = Q6_V_vsplat_R(x1e_f32_to_u32(80.0f)), lo = Q6_V_vsplat_R(x1e_f32_to_u32(-80.0f)), log2e = Q6_V_vsplat_R(x1e_f32_to_u32(1.44269504089f));
    const HVX_Vector magic = Q6_V_vsplat_R(x1e_f32_to_u32(12582912.0f)), ln2hi = Q6_V_vsplat_R(x1e_f32_to_u32(0.693359375f)), ln2lo = Q6_V_vsplat_R(x1e_f32_to_u32(-2.12194440e-4f));
    const HVX_Vector c[5] = { Q6_V_vsplat_R(x1e_f32_to_u32(0.04166667f)), Q6_V_vsplat_R(x1e_f32_to_u32(0.16666667f)), Q6_V_vsplat_R(x1e_f32_to_u32(0.5f)),
                              Q6_V_vsplat_R(x1e_f32_to_u32(1.0f)), Q6_V_vsplat_R(x1e_f32_to_u32(1.0f)) }, c5 = Q6_V_vsplat_R(x1e_f32_to_u32(0.00833333f));
    HVX_Vector km[4], kf[4], r[4], p[4];
#define X1E_FOUR(what) for (uint32_t k = 0u; k < 4u; ++k) { what; }
    X1E_FOUR(x[k] = Q6_Vsf_vmax_VsfVsf(Q6_Vsf_vmin_VsfVsf(x[k], hi), lo))
    X1E_FOUR(km[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x[k], log2e)))
    X1E_FOUR(km[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(km[k], magic)))
    X1E_FOUR(kf[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(km[k], magic)))
    X1E_FOUR(r[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(kf[k], ln2hi)))
    X1E_FOUR(r[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(x[k], r[k])))
    X1E_FOUR(kf[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(kf[k], ln2lo)))
    X1E_FOUR(r[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(r[k], kf[k])))
    X1E_FOUR(p[k] = c5)
    for (uint32_t q = 0u; q < 5u; ++q) {
        X1E_FOUR(p[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(r[k], p[k])))
        X1E_FOUR(p[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(c[q], p[k])))
    }
    X1E_FOUR(x[k] = Q6_Vw_vadd_VwVw(p[k], Q6_Vw_vasl_VwR(Q6_Vw_vsub_VwVw(km[k], magic), 23)))
#undef X1E_FOUR
}

/* Vectorized Newton-Raphson 1/x on positive 32-lane IEEE sf */
static inline HVX_Vector x1e_hvx_rcp_sf(HVX_Vector x) {
    const HVX_Vector v_magic = Q6_V_vsplat_R(0x7EEEEBB3u);
    const HVX_Vector v_two   = Q6_V_vsplat_R(x1e_f32_to_u32(2.0f));
    HVX_Vector y = Q6_Vw_vsub_VwVw(v_magic, x);
    for (int it = 0; it < 3; ++it) {
        HVX_Vector xy = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, y));
        HVX_Vector t  = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(v_two, xy));
        y = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(y, t));
    }
    return y;
}

/* Signed, zero-safe 1/x on 32-lane IEEE sf (returns 0 when |x| <= 1e-12) */
static inline HVX_Vector x1e_hvx_rcp_signed_sf(HVX_Vector x) {
    const HVX_Vector v_abs = Q6_V_vand_VV(x, Q6_V_vsplat_R(0x7FFFFFFFu));
    const HVX_Vector v_sgn = Q6_V_vand_VV(x, Q6_V_vsplat_R(0x80000000u));
    const HVX_VectorPred q_nz = Q6_Q_vcmp_gt_VsfVsf(v_abs, Q6_V_vsplat_R(x1e_f32_to_u32(1e-12f)));
    HVX_Vector y = Q6_V_vor_VV(x1e_hvx_rcp_sf(v_abs), v_sgn);
    return Q6_V_vmux_QVV(q_nz, y, Q6_V_vzero());
}

/* Vectorized 1/sqrt(max(x, 1e-12)) on 32-lane IEEE sf */
static inline HVX_Vector x1e_hvx_rsqrt_sf(HVX_Vector x) {
    x = Q6_Vsf_vmax_VsfVsf(x, Q6_V_vsplat_R(x1e_f32_to_u32(1e-12f)));
    const HVX_Vector v_half_x = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, Q6_V_vsplat_R(x1e_f32_to_u32(0.5f))));
    const HVX_Vector v_3h = Q6_V_vsplat_R(x1e_f32_to_u32(1.5f));
    HVX_Vector y = Q6_Vw_vsub_VwVw(Q6_V_vsplat_R(0x5f3759dfu), Q6_Vw_vasr_VwR(x, 1));
    for (int it = 0; it < 3; ++it) {
        HVX_Vector yy = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(y, y));
        HVX_Vector t  = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(v_3h, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(v_half_x, yy))));
        y = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(y, t));
    }
    return y;
}

static inline HVX_Vector x1e_hvx_sigmoid_sf(HVX_Vector x) {
    const HVX_Vector v_1 = Q6_V_vsplat_R(x1e_f32_to_u32(1.0f));
    const HVX_Vector v_neg_x = Q6_V_vxor_VV(x, Q6_V_vsplat_R(0x80000000u));
    const HVX_Vector denom = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v_1, x1e_hvx_exp_sf(v_neg_x)));
    return x1e_hvx_rcp_sf(denom);
}

static inline HVX_Vector x1e_hvx_act_sf(HVX_Vector x, uint32_t act) {
    const HVX_Vector v_sign = Q6_V_vsplat_R(0x80000000u);
    switch (act) {
    case X1E_NPU_ACT_SIGMOID:
        return x1e_hvx_sigmoid_sf(x);
    case X1E_NPU_ACT_SILU:
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, x1e_hvx_sigmoid_sf(x)));
    case X1E_NPU_ACT_GELU: {
        /* 0.5*x*(1 + tanh(t)) = x * sigmoid(2*t), t = 0.7978845608*(x + 0.044715*x^3) */
        const HVX_Vector vc0 = Q6_V_vsplat_R(x1e_f32_to_u32(0.044715f));
        const HVX_Vector vc1 = Q6_V_vsplat_R(x1e_f32_to_u32(2.0f * 0.7978845608f));
        HVX_Vector x2 = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, x));
        HVX_Vector x3 = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x2, x));
        HVX_Vector inner = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(x, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(vc0, x3))));
        HVX_Vector u = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(vc1, inner));
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, x1e_hvx_sigmoid_sf(u)));
    }
    case X1E_NPU_ACT_GELU_SIGMOID:
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, x1e_hvx_sigmoid_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, Q6_V_vsplat_R(x1e_f32_to_u32(1.702f)))))));
    case X1E_NPU_ACT_HARDSWISH: {
        const HVX_Vector v0 = Q6_V_vzero();
        const HVX_Vector v3 = Q6_V_vsplat_R(x1e_f32_to_u32(3.0f));
        const HVX_Vector v6 = Q6_V_vsplat_R(x1e_f32_to_u32(6.0f));
        const HVX_Vector v_sixth = Q6_V_vsplat_R(x1e_f32_to_u32(1.0f / 6.0f));
        HVX_Vector c = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(x, v3));
        c = Q6_Vsf_vmax_VsfVsf(c, v0);
        c = Q6_Vsf_vmin_VsfVsf(c, v6);
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(c, v_sixth))));
    }
    case X1E_NPU_ACT_TANH: {
        /* 2 * sigmoid(2*x) - 1, clamping 2x to [-18, 18] */
        const HVX_Vector v_1 = Q6_V_vsplat_R(x1e_f32_to_u32(1.0f));
        const HVX_Vector v_2 = Q6_V_vsplat_R(x1e_f32_to_u32(2.0f));
        const HVX_Vector v_hi = Q6_V_vsplat_R(x1e_f32_to_u32(18.0f));
        const HVX_Vector v_lo = Q6_V_vsplat_R(x1e_f32_to_u32(-18.0f));
        HVX_Vector x2 = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, v_2));
        x2 = Q6_Vsf_vmin_VsfVsf(Q6_Vsf_vmax_VsfVsf(x2, v_lo), v_hi);
        HVX_Vector s = x1e_hvx_sigmoid_sf(x2);
        return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(s, v_2)), v_1));
    }
    case X1E_NPU_ACT_NEG:
        return Q6_V_vxor_VV(x, v_sign);
    case X1E_NPU_ACT_ABS:
        return Q6_V_vand_VV(x, Q6_V_vsplat_R(0x7FFFFFFFu));
    case X1E_NPU_ACT_SQRT: {
        const HVX_VectorPred q_pos = Q6_Q_vcmp_gt_VsfVsf(x, Q6_V_vzero());
        HVX_Vector r = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x, x1e_hvx_rsqrt_sf(x)));
        return Q6_V_vmux_QVV(q_pos, r, Q6_V_vzero());
    }
    case X1E_NPU_ACT_RSQRT:
        return x1e_hvx_rsqrt_sf(x);
    case X1E_NPU_ACT_EXP:
        return x1e_hvx_exp_sf(x);
    default:
        return x;
    }
}

/* Fast -nostdlib float32 math approximations (~1e-6 precision) */
static inline float x1e_fast_expf(float x) {
    if (x > 88.0f) return 1.6516362e38f;
    if (x < -87.0f) return 0.0f;
    const float log2e = 1.44269504089f;
    const float ln2_hi = 0.693359375f;
    const float ln2_lo = -2.12194440e-4f;
    float fx = x * log2e;
    int32_t k = (int32_t)(fx >= 0.0f ? (fx + 0.5f) : (fx - 0.5f));
    float kf = (float)k;
    float r = (x - kf * ln2_hi) - kf * ln2_lo;
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.04166667f + r * 0.00833333f))));
    uint32_t bits;
    __builtin_memcpy(&bits, &p, 4u);
    bits = (uint32_t)((int32_t)bits + (k << 23));
    float out;
    __builtin_memcpy(&out, &bits, 4u);
    return out;
}

static inline float x1e_fast_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    uint32_t u;
    __builtin_memcpy(&u, &x, 4u);
    u = 0x1fbd1df5u + (u >> 1);
    float y;
    __builtin_memcpy(&y, &u, 4u);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
}

static __attribute__((noinline, minsize)) float x1e_apply_act(float v, uint32_t act) {
    switch (act) {
    case X1E_NPU_ACT_RELU:      return (v > 0.0f) ? v : 0.0f;
    case X1E_NPU_ACT_RELU6:     return (v < 0.0f) ? 0.0f : ((v > 6.0f) ? 6.0f : v);
    case X1E_NPU_ACT_SIGMOID:   return 1.0f / (1.0f + x1e_fast_expf(-v));
    case X1E_NPU_ACT_SILU:      return v / (1.0f + x1e_fast_expf(-v));
    case X1E_NPU_ACT_GELU_SIGMOID: return v / (1.0f + x1e_fast_expf(-1.702f * v));
    case X1E_NPU_ACT_GELU: {
        float t = 0.7978845608f * (v + 0.044715f * v * v * v);
        float e = x1e_fast_expf(t < -9.0f ? -18.0f : (t > 9.0f ? 18.0f : 2.0f * t));
        float th = (e - 1.0f) / (e + 1.0f);
        return 0.5f * v * (1.0f + th);
    }
    case X1E_NPU_ACT_HARDSWISH: {
        float c = v + 3.0f;
        if (c < 0.0f) c = 0.0f;
        if (c > 6.0f) c = 6.0f;
        return v * (c * (1.0f / 6.0f));
    }
    case X1E_NPU_ACT_TANH: {
        if (v > 9.0f) return 1.0f;
        if (v < -9.0f) return -1.0f;
        float e = x1e_fast_expf(2.0f * v);
        return (e - 1.0f) / (e + 1.0f);
    }
    case X1E_NPU_ACT_NEG:       return -v;
    case X1E_NPU_ACT_ABS:       return (v < 0.0f) ? -v : v;
    case X1E_NPU_ACT_SQRT:      return x1e_fast_sqrtf(v);
    case X1E_NPU_ACT_RSQRT: {
        float s = x1e_fast_sqrtf(v > 1e-12f ? v : 1e-12f);
        return 1.0f / s;
    }
    case X1E_NPU_ACT_EXP:       return x1e_fast_expf(v);
    default:                    return v;
    }
}

/* ==================== HMX FP16 Tile Pack / Unpack ==================== */
/*
 * HMX FP16 tile geometry (32x32, 2048 bytes = 16 HVX 128B vectors):
 *   A tile [32 rows, 32 cols]: vector v (0..15) holds row (2v) and row (2v+1) interleaved u16.
 *   B tile [32 K,    32 N]:    vector v (0..15) holds k (2v) and k (2v+1) interleaved u16.
 *   C tile [32 M,    32 N]:    vector v (0..15) holds row (2v) and row (2v+1) interleaved u16.
 */

static inline HVX_Vector hvx_loadu_masked_f16(const __fp16 *ptr, uint32_t valid_elms) {
    if (valid_elms >= 64u) {
        if (((uintptr_t)ptr & 127u) == 0u) return *(const HVX_Vector *)ptr;
        if (((uintptr_t)ptr & 4095u) <= (4096u - 128u)) {
            HVX_Vector v0 = *(const HVX_Vector *)((uintptr_t)ptr & ~127u);
            HVX_Vector v1 = *(const HVX_Vector *)(((uintptr_t)ptr & ~127u) + 128u);
            return Q6_V_valign_VVR(v1, v0, (size_t)(uintptr_t)ptr);
        }
    }
    if (valid_elms == 0u) return Q6_V_vzero();
    /* Vectorized masked load touching only 128B blocks containing live elements (adapted from Surface-X2). */
    const uint32_t lim = (valid_elms >= 64u) ? 64u : valid_elms;
    const uintptr_t at = (uintptr_t)ptr, first = at & ~(uintptr_t)127u, last = (at + 2u * lim - 1u) & ~(uintptr_t)127u;
    const HVX_Vector v = Q6_V_valign_VVR(*(const HVX_Vector *)last, *(const HVX_Vector *)first, (size_t)at);
    return lim == 64u ? v : Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * lim), v, Q6_V_vzero());
}

/* Store the first nb (1..128) bytes of v at any address with byte-masked aligned stores. */
static inline void x1e_vstoreu_bytes(void *ptr, HVX_Vector v, uint32_t nb) {
    const uintptr_t a = (uintptr_t)ptr & ~(uintptr_t)127u;
    const uint32_t off = (uint32_t)((uintptr_t)ptr & 127u);
    const uint32_t end = off + nb;
    const HVX_Vector vr = Q6_V_vlalign_VVR(v, v, off);
    HVX_VectorPred q0 = Q6_Q_not_Q(Q6_Q_vsetq_R(off));
    if (end < 128u) q0 = Q6_Q_and_QQ(q0, Q6_Q_vsetq_R(end));
    Q6_vmem_QRIV(q0, (HVX_Vector *)a, vr);
    if (end > 128u) Q6_vmem_QRIV(Q6_Q_vsetq_R(end - 128u), (HVX_Vector *)(a + 128u), vr);
}

static inline void hvx_storeu_f16_unaligned(__fp16 *ptr, HVX_Vector v) {
    *(HVX_UVector *)ptr = v;   /* vmemu: one unaligned store of all 128 bytes */
}

/* Pack row-major [rows, cols] -> tile_out[row_tile][col_tile][2048B] (n_col_tiles = ceil(cols/32)) */
typedef struct {
    const __fp16 *src;
    __fp16       *tiles_out;
    uint32_t      rows;
    uint32_t      cols;
    uint32_t      src_stride;
    uint32_t      row_start;
    uint32_t      n_rows_blk;
    uint32_t      n_col_tiles;
} hmx_pack_rm_ctx_t;

static void hmx_pack_rm_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_pack_rm_ctx_t *p = (const hmx_pack_rm_ctx_t *)vctx;
    const uint32_t M_pad = (p->n_rows_blk + 31u) & ~31u;
    const uint32_t pair_total = M_pad >> 1;
    const uint32_t chunk = (pair_total + nt - 1u) / nt;
    const uint32_t ps = tid * chunk;
    uint32_t pe = ps + chunk;
    if (pe > pair_total) pe = pair_total;
    const uint32_t n_kt = p->n_col_tiles;
    const HVX_Vector vzero = Q6_V_vzero();

    for (uint32_t rp = ps; rp < pe; ++rp) {
        const uint32_t r0 = rp * 2u;
        const uint32_t r_tile = rp >> 4;
        const uint32_t r_vec = rp & 15u;
        const uint32_t g0 = p->row_start + r0;
        const uint32_t g1 = g0 + 1u;
        const __fp16 *s0 = (g0 < p->rows && r0 < p->n_rows_blk) ? (p->src + (size_t)g0 * p->src_stride) : NULL;
        const __fp16 *s1 = (g1 < p->rows && (r0 + 1u) < p->n_rows_blk) ? (p->src + (size_t)g1 * p->src_stride) : NULL;
        HVX_Vector *dst_row_tiles = (HVX_Vector *)(p->tiles_out + (size_t)r_tile * n_kt * X1E_HMX_TILE_ELMS);

        uint32_t c = 0u;
        for (; c + 64u <= p->cols; c += 64u) {
            HVX_Vector v0 = s0 ? *(const HVX_UVector *)(s0 + c) : vzero;
            HVX_Vector v1 = s1 ? *(const HVX_UVector *)(s1 + c) : vzero;
            HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
            const uint32_t kt = c >> 5;
            dst_row_tiles[(size_t)(kt + 0u) * 16u + r_vec] = Q6_V_lo_W(vp);
            dst_row_tiles[(size_t)(kt + 1u) * 16u + r_vec] = Q6_V_hi_W(vp);
        }
        if (c < p->cols) {
            const uint32_t rem = p->cols - c;
            HVX_Vector v0 = s0 ? hvx_loadu_masked_f16(s0 + c, rem) : vzero;
            HVX_Vector v1 = s1 ? hvx_loadu_masked_f16(s1 + c, rem) : vzero;
            HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
            const uint32_t kt = c >> 5;
            dst_row_tiles[(size_t)(kt + 0u) * 16u + r_vec] = Q6_V_lo_W(vp);
            if (rem > 32u && (kt + 1u) < n_kt) {
                dst_row_tiles[(size_t)(kt + 1u) * 16u + r_vec] = Q6_V_hi_W(vp);
            }
        }
    }
}

/* Pack [N, K] transposed matrix -> wt_tiles[n_tile][k_tile][2048B] */
/* Uses 5-stage vshuff from ggml-hexagon/htp/hmx-utils.h (MIT) */
typedef struct {
    const __fp16 *src;
    __fp16       *tiles_out;
    uint32_t      N;
    uint32_t      K;
    uint32_t      src_stride;
    uint32_t      n_start;
    uint32_t      n_blk;
    uint32_t      n_k_tiles;
} hmx_pack_trans_ctx_t;

static inline void hmx_trans_32x64_pair(HVX_Vector *dst0, HVX_Vector *dst1,
                                        const __fp16 *src, uint32_t stride_elms,
                                        uint32_t valid_rows, uint32_t valid_cols) {
    HVX_Vector r[8];
    const HVX_Vector vzero = Q6_V_vzero();
    for (uint32_t g = 0u; g < 4u; ++g) {
        const uint32_t br = 8u * g;
        for (uint32_t j = 0u; j < 8u; ++j) {
            r[j] = (br + j < valid_rows) ? hvx_loadu_masked_f16(src + (size_t)(br + j) * stride_elms, valid_cols) : vzero;
        }
        HVX_VectorPair p01 = Q6_W_vshuff_VVR(r[1], r[0], -4);
        HVX_VectorPair p23 = Q6_W_vshuff_VVR(r[3], r[2], -4);
        HVX_VectorPair p45 = Q6_W_vshuff_VVR(r[5], r[4], -4);
        HVX_VectorPair p67 = Q6_W_vshuff_VVR(r[7], r[6], -4);
        r[0] = Q6_V_lo_W(p01); r[1] = Q6_V_hi_W(p01);
        r[2] = Q6_V_lo_W(p23); r[3] = Q6_V_hi_W(p23);
        r[4] = Q6_V_lo_W(p45); r[5] = Q6_V_hi_W(p45);
        r[6] = Q6_V_lo_W(p67); r[7] = Q6_V_hi_W(p67);

        HVX_VectorPair p02 = Q6_W_vshuff_VVR(r[2], r[0], -8);
        HVX_VectorPair p13 = Q6_W_vshuff_VVR(r[3], r[1], -8);
        HVX_VectorPair p46 = Q6_W_vshuff_VVR(r[6], r[4], -8);
        HVX_VectorPair p57 = Q6_W_vshuff_VVR(r[7], r[5], -8);
        r[0] = Q6_V_lo_W(p02); r[2] = Q6_V_hi_W(p02);
        r[1] = Q6_V_lo_W(p13); r[3] = Q6_V_hi_W(p13);
        r[4] = Q6_V_lo_W(p46); r[6] = Q6_V_hi_W(p46);
        r[5] = Q6_V_lo_W(p57); r[7] = Q6_V_hi_W(p57);

        HVX_VectorPair p04 = Q6_W_vshuff_VVR(r[4], r[0], -16);
        HVX_VectorPair p15 = Q6_W_vshuff_VVR(r[5], r[1], -16);
        HVX_VectorPair p26 = Q6_W_vshuff_VVR(r[6], r[2], -16);
        HVX_VectorPair p37 = Q6_W_vshuff_VVR(r[7], r[3], -16);

        dst0[0u + g]  = Q6_V_lo_W(p04); dst0[4u + g]  = Q6_V_hi_W(p04);
        dst0[8u + g]  = Q6_V_lo_W(p26); dst0[12u + g] = Q6_V_hi_W(p26);
        if (dst1) {
            dst1[0u + g]  = Q6_V_lo_W(p15); dst1[4u + g]  = Q6_V_hi_W(p15);
            dst1[8u + g]  = Q6_V_lo_W(p37); dst1[12u + g] = Q6_V_hi_W(p37);
        }
    }
    for (uint32_t t = 0u; t < (dst1 ? 2u : 1u); ++t) {
        HVX_Vector *d = t ? dst1 : dst0;
        for (uint32_t p0 = 0u; p0 < 16u; p0 += 4u) {
            HVX_Vector a = d[p0 + 0u], b = d[p0 + 1u], c = d[p0 + 2u], d3 = d[p0 + 3u];
            HVX_VectorPair pab = Q6_W_vshuff_VVR(b, a, -32);
            HVX_VectorPair pcd = Q6_W_vshuff_VVR(d3, c, -32);
            HVX_VectorPair o0 = Q6_W_vshuff_VVR(Q6_V_lo_W(pcd), Q6_V_lo_W(pab), -64);
            HVX_VectorPair o1 = Q6_W_vshuff_VVR(Q6_V_hi_W(pcd), Q6_V_hi_W(pab), -64);
            d[p0 + 0u] = Q6_V_lo_W(o0); d[p0 + 1u] = Q6_V_hi_W(o0);
            d[p0 + 2u] = Q6_V_lo_W(o1); d[p0 + 3u] = Q6_V_hi_W(o1);
        }
    }
}

static void hmx_pack_trans_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_pack_trans_ctx_t *p = (const hmx_pack_trans_ctx_t *)vctx;
    const uint32_t n_nt = (p->n_blk + 31u) >> 5;
    const uint32_t chunk = (n_nt + nt - 1u) / nt;
    const uint32_t ns = tid * chunk;
    uint32_t ne = ns + chunk;
    if (ne > n_nt) ne = n_nt;

    for (uint32_t nt_idx = ns; nt_idx < ne; ++nt_idx) {
        const uint32_t row0 = p->n_start + nt_idx * 32u;
        const uint32_t valid_r = (row0 < p->N) ? ((p->N - row0 >= 32u) ? 32u : (p->N - row0)) : 0u;
        const __fp16 *srow = p->src + (size_t)row0 * p->src_stride;
        HVX_Vector *wt_base = (HVX_Vector *)(p->tiles_out + (size_t)nt_idx * p->n_k_tiles * X1E_HMX_TILE_ELMS);
        for (uint32_t k = 0u; k < p->K; k += 64u) {
            const uint32_t kt = k >> 5;
            const uint32_t valid_c = p->K - k;
            HVX_Vector *d0 = wt_base + (size_t)kt * 16u;
            HVX_Vector *d1 = (kt + 1u < p->n_k_tiles) ? (wt_base + (size_t)(kt + 1u) * 16u) : NULL;
            hmx_trans_32x64_pair(d0, d1, srow + k, p->src_stride, valid_r, valid_c);
        }
    }
}

/* Unpack HMX C tiles [m_tile][n_tile][2048B] -> row-major C[M, N] + optional bias[N] + act */
typedef struct {
    const __fp16 *tiles_in;
    __fp16       *dst;
    const __fp16 *bias;        /* length N, or NULL */
    uint32_t      bias_per_row;/* 0: bias[col], 1: bias[row] */
    uint32_t      M;
    uint32_t      N;
    uint32_t      dst_stride;
    uint32_t      m_start;
    uint32_t      m_blk;
    uint32_t      n_start;
    uint32_t      n_blk;
    uint32_t      n_n_tiles;
    uint32_t      act;
} hmx_unpack_ctx_t;

static __attribute__((noinline)) HVX_Vector hmx_vec_act_slow_f16(HVX_Vector v, uint32_t act, uint32_t n_act) {
    if (act == X1E_NPU_ACT_NEG) return Q6_V_vxor_VV(v, Q6_V_vsplat_R(0x80008000u));
    if (act == X1E_NPU_ACT_ABS) return Q6_V_vand_VV(v, Q6_V_vsplat_R(0x7FFF7FFFu));
    if (act <= X1E_NPU_ACT_GELU_SIGMOID) {
        const HVX_Vector vzero = Q6_V_vzero();
        const HVX_VectorPair w = Q6_Wqf32_vmpy_VhfVhf(v, Q6_V_vsplat_R(0x3C003C00u));
        const HVX_Vector re = x1e_hvx_act_sf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(w)), act);
        const HVX_Vector ro = x1e_hvx_act_sf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(w)), act);
        return qf32_even_odd_to_f16(Q6_Vqf32_vadd_VsfVsf(re, vzero), Q6_Vqf32_vadd_VsfVsf(ro, vzero));
    }
    __fp16 tmp[64] __attribute__((aligned(128)));
    *(HVX_Vector *)tmp = v;
    const uint32_t lim = (n_act < 64u) ? n_act : 64u;
    for (uint32_t i = 0u; i < lim; ++i) tmp[i] = (__fp16)x1e_apply_act((float)tmp[i], act);
    return *(const HVX_Vector *)tmp;
}

static inline HVX_Vector hmx_vec_add_bias_act_f16_n(HVX_Vector v, HVX_Vector vbias,
                                                    uint32_t has_bias, uint32_t act, uint32_t n_act) {
    if (has_bias) {
        /* hf + hf in qf16, then back to hf: 2 ops instead of 2 widening multiplies + 2 adds +
         * narrow. One fp16 rounding either way. */
        v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(v, vbias));
    }
    if (act == X1E_NPU_ACT_RELU) {
        return Q6_Vhf_vmax_VhfVhf(v, Q6_V_vzero());
    }
    if (act == X1E_NPU_ACT_RELU6) {
        v = Q6_Vhf_vmax_VhfVhf(v, Q6_V_vzero());
        return Q6_Vhf_vmin_VhfVhf(v, Q6_V_vsplat_R(0x46004600u)); /* 6.0f16 = 0x4600 */
    }
    if (act != X1E_NPU_ACT_NONE) {
        return hmx_vec_act_slow_f16(v, act, n_act);
    }
    return v;
}

static inline HVX_Vector hmx_vec_add_bias_act_f16(HVX_Vector v, HVX_Vector vbias,
                                                  uint32_t has_bias, uint32_t act) {
    return hmx_vec_add_bias_act_f16_n(v, vbias, has_bias, act, 64u);
}

static void hmx_unpack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_unpack_ctx_t *p = (const hmx_unpack_ctx_t *)vctx;
    const uint32_t valid_rows = (p->m_start + p->m_blk <= p->M) ? p->m_blk : (p->M > p->m_start ? p->M - p->m_start : 0u);
    const uint32_t valid_cols = (p->n_start + p->n_blk <= p->N) ? p->n_blk : (p->N > p->n_start ? p->N - p->n_start : 0u);
    const uint32_t n_pairs = (valid_rows + 1u) >> 1;
    const uint32_t chunk = (n_pairs + nt - 1u) / nt;
    const uint32_t ps = tid * chunk;
    uint32_t pe = ps + chunk;
    if (pe > n_pairs) pe = n_pairs;

    for (uint32_t rp = ps; rp < pe; ++rp) {
        const uint32_t r0 = rp * 2u;
        const uint32_t r1 = r0 + 1u;
        const uint32_t r_tile = rp >> 4;
        const uint32_t r_vec = rp & 15u;
        const HVX_Vector *src_tiles = (const HVX_Vector *)(p->tiles_in + (size_t)r_tile * p->n_n_tiles * X1E_HMX_TILE_ELMS);
        __fp16 *d0 = p->dst + (size_t)(p->m_start + r0) * p->dst_stride + p->n_start;
        __fp16 *d1 = (r1 < valid_rows) ? (p->dst + (size_t)(p->m_start + r1) * p->dst_stride + p->n_start) : NULL;

        HVX_Vector vb_r0 = Q6_V_vzero(), vb_r1 = Q6_V_vzero();
        if (p->bias && p->bias_per_row) {
            uint16_t u0, u1 = 0u;
            __builtin_memcpy(&u0, &p->bias[p->m_start + r0], 2u);
            vb_r0 = Q6_V_vsplat_R(((uint32_t)u0 << 16) | u0);
            if (d1) {
                __builtin_memcpy(&u1, &p->bias[p->m_start + r1], 2u);
                vb_r1 = Q6_V_vsplat_R(((uint32_t)u1 << 16) | u1);
            }
        }

        uint32_t c = 0u;
        for (; c + 64u <= valid_cols; c += 64u) {
            const uint32_t nt_idx = c >> 5;
            HVX_Vector t0 = src_tiles[(size_t)(nt_idx + 0u) * 16u + r_vec];
            HVX_Vector t1 = src_tiles[(size_t)(nt_idx + 1u) * 16u + r_vec];
            HVX_VectorPair vd = Q6_W_vdeal_VVR(t1, t0, -2);
            HVX_Vector row0 = Q6_V_lo_W(vd);
            HVX_Vector row1 = Q6_V_hi_W(vd);
            if (p->bias && !p->bias_per_row) {
                HVX_Vector vb = hvx_loadu_masked_f16(p->bias + p->n_start + c, 64u);
                row0 = hmx_vec_add_bias_act_f16(row0, vb, 1u, p->act);
                if (d1) row1 = hmx_vec_add_bias_act_f16(row1, vb, 1u, p->act);
            } else if (p->bias || p->act != X1E_NPU_ACT_NONE) {
                row0 = hmx_vec_add_bias_act_f16(row0, vb_r0, p->bias ? 1u : 0u, p->act);
                if (d1) row1 = hmx_vec_add_bias_act_f16(row1, vb_r1, p->bias ? 1u : 0u, p->act);
            }
            hvx_storeu_f16_unaligned(d0 + c, row0);
            if (d1) hvx_storeu_f16_unaligned(d1 + c, row1);
        }
        if (c < valid_cols) {
            const uint32_t rem = valid_cols - c;
            const uint32_t nt_idx = c >> 5;
            HVX_Vector t0 = src_tiles[(size_t)(nt_idx + 0u) * 16u + r_vec];
            HVX_Vector t1 = (rem > 32u && (nt_idx + 1u) < p->n_n_tiles) ? src_tiles[(size_t)(nt_idx + 1u) * 16u + r_vec] : Q6_V_vzero();
            HVX_VectorPair vd = Q6_W_vdeal_VVR(t1, t0, -2);
            HVX_Vector row0 = Q6_V_lo_W(vd);
            HVX_Vector row1 = Q6_V_hi_W(vd);
            if (rem <= 32u && d1 != NULL &&
                (p->act == X1E_NPU_ACT_SILU || p->act == X1E_NPU_ACT_SIGMOID)) {
                if (p->bias) {
                    HVX_Vector vb0 = p->bias_per_row ? vb_r0 : hvx_loadu_masked_f16(p->bias + p->n_start + c, rem);
                    HVX_Vector vb1 = p->bias_per_row ? vb_r1 : vb0;
                    row0 = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(row0, vb0));
                    row1 = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(row1, vb1));
                }
                const HVX_VectorPred q64 = Q6_Q_vsetq_R(64u);
                HVX_Vector comb = Q6_V_vmux_QVV(q64, row0, Q6_V_vror_VR(row1, 64));
                comb = hmx_vec_add_bias_act_f16_n(comb, Q6_V_vzero(), 0u, p->act, 64u);
                row0 = comb;
                row1 = Q6_V_vror_VR(comb, 64);
            } else if (p->bias && !p->bias_per_row) {
                HVX_Vector vb = hvx_loadu_masked_f16(p->bias + p->n_start + c, rem);
                row0 = hmx_vec_add_bias_act_f16_n(row0, vb, 1u, p->act, rem);
                if (d1) row1 = hmx_vec_add_bias_act_f16_n(row1, vb, 1u, p->act, rem);
            } else if (p->bias || p->act != X1E_NPU_ACT_NONE) {
                row0 = hmx_vec_add_bias_act_f16_n(row0, vb_r0, p->bias ? 1u : 0u, p->act, rem);
                if (d1) row1 = hmx_vec_add_bias_act_f16_n(row1, vb_r1, p->bias ? 1u : 0u, p->act, rem);
            }
            x1e_vstoreu_bytes(d0 + c, row0, 2u * rem);
            if (d1) x1e_vstoreu_bytes(d1 + c, row1, 2u * rem);
        }
    }
}

/* ==================== Core HMX FP16 Tiled GEMM Driver ==================== */
/*
 * Computes C[M, N] = act(A[M, K] * op(B) + bias)
 * Supports:
 *   - transB = (flags & X1E_NPU_GEMM_FLAG_TRANSB)
 *   - B prepacked in tiles [n_tile][k_tile][2048B] if (flags & X1E_NPU_GEMM_FLAG_B_PREPACKED)
 *   - K up to arbitrary size by splitting K in chunks of <= 1024 inside VTCM scratch or 2048 when small
 */
typedef void (*x1e_pool_run_fn_t)(uint32_t nt, void (*fn)(uint32_t, uint32_t, void *), void *ctx);

static inline void hmx_exec_tiles_gemm_f16_layout(const uint8_t *vtcm_A, const uint8_t *vtcm_B,
                                                  uint8_t *vtcm_C, uint8_t *vtcm_scales,
                                                  uint32_t n_mt, uint32_t n_nt, uint32_t n_kt,
                                                  uint32_t relu_hw, uint32_t out_nt_major) {
    int lrc = x1e_hvx_lock_scoped();
    int mlrc = g_x1e_hmx_held ? -1 : x1e_hmx_hw_lock_scoped();
    hmx_init_scales_1_0(vtcm_scales);
    for (uint32_t j = 0u; j < n_nt; ++j) {
        const uint8_t *wt_col = vtcm_B + (size_t)j * n_kt * X1E_HMX_TILE_BYTES;
        for (uint32_t i = 0u; i < n_mt; ++i) {
            const uint8_t *act_row = vtcm_A + (size_t)i * n_kt * X1E_HMX_TILE_BYTES;
            uint8_t *out_tile = vtcm_C + (out_nt_major
                ? ((size_t)j * n_mt + i)
                : ((size_t)i * n_nt + j)) * X1E_HMX_TILE_BYTES;
            hmx_clracc_f16();
            hmx_mac_tiles_f16(act_row, wt_col, n_kt);
            hmx_set_bias_vtcm(vtcm_scales);
            if (relu_hw) hmx_store_after_pos_f16(out_tile, 0u);
            else         hmx_store_after_f16(out_tile, 0u);
        }
    }
    if (!g_x1e_hmx_held) x1e_hmx_hw_unlock_scoped(mlrc);
    x1e_hvx_unlock_scoped(lrc);
}

static inline void hmx_exec_tiles_gemm_f16(const uint8_t *vtcm_A, const uint8_t *vtcm_B,
                                           uint8_t *vtcm_C, uint8_t *vtcm_scales,
                                           uint32_t n_mt, uint32_t n_nt, uint32_t n_kt,
                                           uint32_t relu_hw) {
    hmx_exec_tiles_gemm_f16_layout(vtcm_A, vtcm_B, vtcm_C, vtcm_scales, n_mt, n_nt, n_kt, relu_hw, 0u);
}

static __attribute__((noinline, minsize)) int x1e_hmx_prepack_b_f16(uint8_t *vtcm_base, x1e_pool_run_fn_t pool_run_fn,
                                        uint32_t N, uint32_t K, uint32_t transB,
                                        const __fp16 *B_src, __fp16 *B_tiles_out) {
    const uint32_t n_nt = (N + 31u) >> 5;
    const uint32_t n_kt = (K + 31u) >> 5;
    if (!transB) {
        int lrc = x1e_hvx_lock_scoped();
        /* B is [K, N]: pack row-major blocks into [n_tile][k_tile][2048B] directly */
        for (uint32_t r = 0u; r < n_kt * 32u; r += 2u) {
            const uint32_t k0 = r, k1 = r + 1u;
            const uint32_t kt = r >> 5;
            const uint32_t kvec = (r >> 1) & 15u;
            const __fp16 *s0 = (k0 < K) ? (B_src + (size_t)k0 * N) : NULL;
            const __fp16 *s1 = (k1 < K) ? (B_src + (size_t)k1 * N) : NULL;
            const HVX_Vector vzero = Q6_V_vzero();
            for (uint32_t c = 0u; c < N; c += 64u) {
                const uint32_t rem = N - c;
                HVX_Vector v0 = s0 ? hvx_loadu_masked_f16(s0 + c, rem) : vzero;
                HVX_Vector v1 = s1 ? hvx_loadu_masked_f16(s1 + c, rem) : vzero;
                HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
                const uint32_t nt = c >> 5;
                HVX_Vector *d0 = (HVX_Vector *)(B_tiles_out + ((size_t)nt * n_kt + kt) * X1E_HMX_TILE_ELMS);
                d0[kvec] = Q6_V_lo_W(vp);
                if (rem > 32u && (nt + 1u) < n_nt) {
                    HVX_Vector *d1 = (HVX_Vector *)(B_tiles_out + ((size_t)(nt + 1u) * n_kt + kt) * X1E_HMX_TILE_ELMS);
                    d1[kvec] = Q6_V_hi_W(vp);
                }
            }
        }
        x1e_hvx_unlock_scoped(lrc);
    } else {
        /* B is [N, K]: 4-thread parallel 5-stage transpose */
        (void)vtcm_base;
        hmx_pack_trans_ctx_t ctx = { B_src, B_tiles_out, N, K, K, 0u, N, n_kt };
        pool_run_fn((n_nt >= 4u) ? 4u : n_nt, hmx_pack_trans_worker, &ctx);
    }
    return 0;
}

/* 4-thread HVX vector memcpy (64KB+ blocks into/from VTCM) */
typedef struct {
    uint8_t       *dst;
    const uint8_t *src;
    size_t         bytes;
} hmx_copy_4t_ctx_t;

static void hmx_copy_4t_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_copy_4t_ctx_t *p = (const hmx_copy_4t_ctx_t *)vctx;
    const size_t nvecs = p->bytes >> 7;
    const size_t chunk = (nvecs + nt - 1u) / nt;
    const size_t vs = (size_t)tid * chunk;
    size_t ve = vs + chunk;
    if (ve > nvecs) ve = nvecs;
    HVX_Vector *d = (HVX_Vector *)p->dst;
    const HVX_Vector *s = (const HVX_Vector *)p->src;
    if ((((uintptr_t)p->dst | (uintptr_t)p->src) & 127u) == 0u) {
        if (ve > vs) x1e_l2fetch_linear(s + vs, (ve - vs) << 7);
        for (size_t i = vs; i < ve; ++i) d[i] = s[i];
    } else {
        size_t off = vs << 7;
        size_t len = (ve > vs) ? ((ve - vs) << 7) : 0u;
        if (len) __builtin_memcpy(p->dst + off, p->src + off, len);
    }
    if (tid == 0u && (p->bytes & 127u)) {
        size_t tail_off = nvecs << 7;
        __builtin_memcpy(p->dst + tail_off, p->src + tail_off, p->bytes & 127u);
    }
}

/* 4-thread pack for non-transposed B[K, N] -> wt_tiles[nt][kt][2048B] */
typedef struct {
    const __fp16 *B;
    __fp16       *tiles_out;
    uint32_t      N, K, n0, n_cur, k0, k_cur, n_nt, n_kt;
    uint32_t      ldb;  /* row stride of B in elements (0 = N) */
} hmx_pack_bt_rm_ctx_t;

static inline HVX_Vector x1e_ld_span_f16(const __fp16 *p, uint32_t n);

static void hmx_pack_bt_rm_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_pack_bt_rm_ctx_t *p = (const hmx_pack_bt_rm_ctx_t *)vctx;
    const size_t ldb = p->ldb ? p->ldb : p->N;
    const uint32_t k_pairs = (p->k_cur + 1u) >> 1;
    const uint32_t chunk = (k_pairs + nt - 1u) / nt;
    const uint32_t ks = tid * chunk;
    uint32_t ke = ks + chunk;
    if (ke > k_pairs) ke = k_pairs;
    const HVX_Vector vzero = Q6_V_vzero();
    for (uint32_t kp = ks; kp < ke; ++kp) {
        if (p->n_cur >= 256u && kp + 2u < ke) {
            const uint32_t pf_n = (p->n_cur < 512u) ? p->n_cur : 512u;
            const uint32_t kg0_n = p->k0 + (kp + 2u) * 2u;
            if (kg0_n < p->K) x1e_l2fetch_linear(p->B + (size_t)kg0_n * ldb + p->n0, (size_t)pf_n * 2u);
            if (kg0_n + 1u < p->K) x1e_l2fetch_linear(p->B + (size_t)(kg0_n + 1u) * ldb + p->n0, (size_t)pf_n * 2u);
        }
        const uint32_t kg0 = p->k0 + kp * 2u, kg1 = kg0 + 1u;
        const uint32_t kt = kp >> 4, kvec = kp & 15u;
        const __fp16 *s0 = (kg0 < p->K) ? (p->B + (size_t)kg0 * ldb + p->n0) : NULL;
        const __fp16 *s1 = (kg1 < p->K) ? (p->B + (size_t)kg1 * ldb + p->n0) : NULL;
        uint32_t c = 0u;
        for (; c + 64u <= p->n_cur; c += 64u) {
            HVX_Vector v0 = s0 ? *(const HVX_UVector *)(s0 + c) : vzero;
            HVX_Vector v1 = s1 ? *(const HVX_UVector *)(s1 + c) : vzero;
            HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
            const uint32_t j = c >> 5;
            ((HVX_Vector *)(p->tiles_out + ((size_t)j * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_lo_W(vp);
            ((HVX_Vector *)(p->tiles_out + ((size_t)(j + 1u) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_hi_W(vp);
        }
        if (c < p->n_cur) {
            const uint32_t rem = p->n_cur - c;
            /* The last spatial block of each channel need not be 64-wide.
             * Load only intersecting vectors, then zero the unused lanes. */
            const HVX_VectorPred valid = Q6_Q_vsetq_R(2u * rem);
            HVX_Vector v0 = s0 ? Q6_V_vmux_QVV(valid, x1e_ld_span_f16(s0 + c, rem), vzero) : vzero;
            HVX_Vector v1 = s1 ? Q6_V_vmux_QVV(valid, x1e_ld_span_f16(s1 + c, rem), vzero) : vzero;
            HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
            const uint32_t j = c >> 5;
            ((HVX_Vector *)(p->tiles_out + ((size_t)j * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_lo_W(vp);
            if (rem > 32u && (j + 1u) < p->n_nt) {
                ((HVX_Vector *)(p->tiles_out + ((size_t)(j + 1u) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_hi_W(vp);
            }
        }
    }
}

/* Full HMX GEMM_FP16 driver: maximizes M_blk/N_blk inside scratch_cap to minimize DDR repacks */
/* Optional phase profiling (enabled per EXEC_GRAPH when X1E_NPU_GRAPH_FLAG_PROFILE is set) */
#ifndef X1E_HMX_N_CAP
#define X1E_HMX_N_CAP 2048u /* max HMX N columns per pass (2048 stable & faster; 4096 hung EXEC_GRAPH) */
#endif
static uint32_t g_x1e_phase_on;
static uint64_t g_x1e_phase[8]; /* 0 packA 1 packB 2 hmx 3 unpack 4 im2col 5 wtB(conv) */
#define X1E_PH_BEGIN() uint64_t _ph_t = g_x1e_phase_on ? read_pcycles() : 0u
#define X1E_PH_MARK(i) do { if (g_x1e_phase_on) { uint64_t _n = read_pcycles(); g_x1e_phase[i] += _n - _ph_t; _ph_t = _n; } } while (0)

typedef struct {
    const __fp16 *tiles_C;
    __fp16       *out;
    const __fp16 *bias;
    uint32_t      C_out, H_out, W_out, Wo_pad, ow0, w_cur, co0, co_cur, row0, n_rows, n_nt, act;
} x1e_convt_unpack_ctx_t;

static const uint8_t *g_x1e_vtcm_root = NULL;
static uint32_t g_x1e_vtcm_root_sz = 0u;

static inline int x1e_ptr_in_vtcm(const void *p, const uint8_t *vtcm_fallback) {
    const uintptr_t base = g_x1e_vtcm_root ? (uintptr_t)g_x1e_vtcm_root : (uintptr_t)vtcm_fallback;
    const size_t sz = g_x1e_vtcm_root ? (size_t)g_x1e_vtcm_root_sz : (8u * 1024u * 1024u);
    return ((uintptr_t)p >= base && (uintptr_t)p < base + sz) ? 1 : 0;
}

static void x1e_convt_unpack_worker(uint32_t tid, uint32_t nt, void *vctx);

typedef struct {
    const uint8_t *vtcm_C;
    __fp16 *C;
    const __fp16 *bias;
    uint32_t m0, n0, m_cur, n_cur, n_mt, n_mt_tot, n_nt;
    uint32_t has_tail_n, rem_n, has_bias, post_act;
} hmx_tile_nc_ep_ctx_t;

static void hmx_tile_nc_ep_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_tile_nc_ep_ctx_t *p = (const hmx_tile_nc_ep_ctx_t *)vctx;
    const uint32_t chunk = (p->n_nt + nt - 1u) / nt;
    const uint32_t j0 = tid * chunk;
    const uint32_t j1 = (j0 + chunk < p->n_nt) ? (j0 + chunk) : p->n_nt;
    const HVX_VectorPred qn = p->has_tail_n ? Q6_Q_vsetq_R(4u * p->rem_n) : Q6_Q_vsetq_R(128u);
    const HVX_Vector vzero = Q6_V_vzero();
    const HVX_Vector vlow16 = Q6_V_vsplat_R(0x0000FFFFu);
    const uint32_t mt0 = p->m0 >> 5;
    const uint32_t nt0 = p->n0 >> 5;
    for (uint32_t j = j0; j < j1; ++j) {
        const uint32_t is_last_nt = (p->has_tail_n && (j + 1u == p->n_nt)) ? 1u : 0u;
        for (uint32_t i = 0u; i < p->n_mt; ++i) {
            const HVX_Vector *src_t = (const HVX_Vector *)(p->vtcm_C + ((size_t)j * p->n_mt + i) * X1E_HMX_TILE_BYTES);
            HVX_Vector *dst_t = (HVX_Vector *)(p->C + (((size_t)nt0 + j) * p->n_mt_tot + mt0 + i) * X1E_HMX_TILE_ELMS);
            const uint32_t c_base = i * 32u;
            for (uint32_t v = 0u; v < 16u; ++v) {
                const uint32_t c0 = c_base + 2u * v, c1 = c0 + 1u;
                if (c0 >= p->m_cur) { dst_t[v] = vzero; continue; }
                HVX_Vector x = src_t[v];
                if (p->has_bias || p->post_act != X1E_NPU_ACT_NONE) {
                    HVX_Vector vb = vzero;
                    if (p->has_bias) {
                        uint16_t u0 = 0u, u1 = 0u;
                        __builtin_memcpy(&u0, &p->bias[p->m0 + c0], 2u);
                        if (c1 < p->m_cur) __builtin_memcpy(&u1, &p->bias[p->m0 + c1], 2u);
                        vb = Q6_V_vsplat_R(((uint32_t)u1 << 16) | u0);
                    }
                    x = hmx_vec_add_bias_act_f16(x, vb, p->has_bias, p->post_act);
                }
                if (c1 >= p->m_cur) x = Q6_V_vand_VV(x, vlow16);
                if (is_last_nt) x = Q6_V_vmux_QVV(qn, x, vzero);
                dst_t[v] = x;
            }
        }
    }
}

/* ldb/ldc: row strides of row-major B[K, N] / C[M, N] in elements (N = dense). Strided B/C are only
 * supported on the plain path (row-major B, row-major C, single K chunk). */
static __attribute__((noinline)) int x1e_hmx_gemm_f16_core(uint8_t *vtcm_base, uint32_t scratch_cap, x1e_pool_run_fn_t pool_run_fn,
                                      uint32_t M, uint32_t N, uint32_t K, uint32_t flags,
                                      const __fp16 *A, const __fp16 *B, const __fp16 *bias,
                                      uint32_t bias_per_row, __fp16 *C, uint32_t row_h, uint32_t row_w,
                                      uint32_t ldb, uint32_t ldc) {
    if (!vtcm_base || scratch_cap < 256u * 1024u) return -1;
    const uint32_t transB = (flags & X1E_NPU_GEMM_FLAG_TRANSB) ? 1u : 0u;
    const uint32_t prepackedB = (flags & X1E_NPU_GEMM_FLAG_B_PREPACKED) ? 1u : 0u;
    const uint32_t prepackedA = (flags & X1E_NPU_CONV_FLAG_A_PREPACKED) ? 1u : 0u;
    const uint32_t in_tile_nc = (!transB && !prepackedB && (flags & X1E_NPU_CONV_FLAG_IN_TILE_NC)) ? 1u : 0u;
    const uint32_t act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;

    const uint32_t n_kt_tot = (K + 31u) >> 5;
    uint32_t M_blk = (M + 31u) & ~31u;
    uint32_t N_blk = (N + 31u) & ~31u;
    if (M_blk > 1024u) M_blk = 1024u;
    /* Wide N passes: every pass costs several thread-pool dispatches plus an HVX/HMX lock
     * round trip (实测 ~50 ms of fixed overhead per cr_td frame at 512). VTCM fits far more. */
    if (N_blk > X1E_HMX_N_CAP) N_blk = X1E_HMX_N_CAP;
    const uint32_t K_pad = (K + 31u) & ~31u;
    uint32_t K_blk = (K_pad > 2048u) ? 2048u : K_pad;
    /* Pack and MAC always consume whole 32-column tiles. In particular,
     * 96 / 2 = 48 would put the last 16 columns of packed B inside C. */
    while (M_blk > 32u || N_blk > 32u || K_blk > 128u) {
        size_t need = ((size_t)M_blk * K_blk + (size_t)N_blk * K_blk + (size_t)M_blk * N_blk) * 2u + 8192u;
        if (need <= scratch_cap) break;
        if (M_blk >= N_blk && M_blk > 64u) M_blk = (M_blk > 512u) ? (((M_blk >> 1) + 31u) & ~31u) : ((M_blk > 256u) ? 256u : ((M_blk >> 1) & ~31u));
        else if (N_blk > 64u) N_blk = (N_blk > 512u) ? (((N_blk >> 1) + 31u) & ~31u) : ((N_blk > 256u) ? 256u : ((N_blk >> 1) & ~31u));
        else if (M_blk > 32u) M_blk = (M_blk > 64u) ? ((M_blk >> 1) & ~31u) : 32u;
        else if (N_blk > 32u) N_blk >>= 1;
        else if (K_blk > 256u) K_blk >>= 1;
        else break;
    }
    K_blk = (K_blk + 31u) & ~31u;
    const uint32_t row_w_pad = (row_w + 31u) & ~31u;
    const uint32_t row_unpack = (in_tile_nc && !(flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) &&
                                 row_h > 1u && (row_w & 31u) != 0u && row_w_pad <= N_blk) ? 1u : 0u;
    if (row_unpack && N > N_blk) {
        N_blk = (N_blk / row_w_pad) * row_w_pad;
    }
    size_t need = ((size_t)M_blk * K_blk + (size_t)N_blk * K_blk + (size_t)M_blk * N_blk) * 2u + 8192u;
    if (need > scratch_cap) return -2;

    uint8_t *vtcm_scales = vtcm_base;
    uint8_t *vtcm_A = vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF;
    uint8_t *vtcm_B = vtcm_A + (size_t)M_blk * K_blk * 2u;
    uint8_t *vtcm_C = vtcm_B + (size_t)N_blk * K_blk * 2u;

    /* For multi-chunk K (rare, only K > ~2048), accumulate partial C in VTCM scratch or DDR */
    const uint32_t multi_k = (K_pad > K_blk) ? 1u : 0u;
    const uint32_t strided = (ldb != N || ldc != N) ? 1u : 0u;
    if (strided && (multi_k || transB || prepackedB || in_tile_nc || row_unpack ||
                    (flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) || ldb < N || ldc < N)) return -3;
    const uint32_t out_tile_nc = (!multi_k && (flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC)) ? 1u : 0u;
    const uint32_t n_mt_tot = (M + 31u) >> 5;
    __fp16 *vtcm_C_tmp = multi_k ? (__fp16 *)(vtcm_C + (size_t)M_blk * N_blk * 2u) : NULL;
    if (multi_k && (size_t)M_blk * N_blk * 2u + ((size_t)M_blk * K_blk + (size_t)N_blk * K_blk + (size_t)M_blk * N_blk) * 2u + 8192u > scratch_cap) {
        M_blk = (M_blk > 64u) ? ((M_blk >> 1) & ~31u) : 32u;
        N_blk = (N_blk > 32u) ? ((N_blk >> 1) & ~31u) : N_blk;
        vtcm_B = vtcm_A + (size_t)M_blk * K_blk * 2u;
        vtcm_C = vtcm_B + (size_t)N_blk * K_blk * 2u;
        vtcm_C_tmp = (__fp16 *)(vtcm_C + (size_t)M_blk * N_blk * 2u);
    }

    for (uint32_t m0 = 0u; m0 < M; m0 += M_blk) {
        const uint32_t m_cur = (M - m0 < M_blk) ? (M - m0) : M_blk;
        const uint32_t n_mt = (m_cur + 31u) >> 5;
        for (uint32_t k0 = 0u; k0 < K; k0 += K_blk) {
            const uint32_t k_cur = (K - k0 < K_blk) ? (K - k0) : K_blk;
            const uint32_t n_kt = (k_cur + 31u) >> 5;
            const uint32_t is_last_k = (k0 + k_cur >= K) ? 1u : 0u;

            /* 1. Pack A[m0:m0+m_cur, k0:k0+k_cur] ONCE per (m0, k0) across all n0! */
            X1E_PH_BEGIN();
            const uint8_t *vtcm_A_exec = vtcm_A;
            if (prepackedA && !multi_k && k0 == 0u && (m0 & 31u) == 0u) {
                const uint8_t *src_a = (const uint8_t *)(A + (size_t)(m0 >> 5) * n_kt * X1E_HMX_TILE_ELMS);
                if (x1e_ptr_in_vtcm(src_a, vtcm_base)) {
                    vtcm_A_exec = src_a;
                } else {
                    const size_t a_bytes = (size_t)n_mt * n_kt * X1E_HMX_TILE_BYTES;
                    hmx_copy_4t_ctx_t actx_cp = { vtcm_A, src_a, a_bytes };
                    pool_run_fn((a_bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &actx_cp);
                }
            } else {
                hmx_pack_rm_ctx_t actx = { A + k0, (__fp16 *)vtcm_A, M, k_cur, K, m0, m_cur, n_kt };
                pool_run_fn((n_mt >= 2u || m_cur >= 8u) ? 4u : 1u, hmx_pack_rm_worker, &actx);
            }
            X1E_PH_MARK(0);

            for (uint32_t n0 = 0u; n0 < N; n0 += N_blk) {
                const uint32_t n_cur = (N - n0 < N_blk) ? (N - n0) : N_blk;
                const uint32_t n_nt = (n_cur + 31u) >> 5;

                /* 2. Pack or 4-thread HVX copy prepacked B into vtcm_B[nt][kt] */
                const uint8_t *vtcm_B_exec = vtcm_B;
                if (in_tile_nc) {
                    const uint32_t nt_start = n0 >> 5;
                    const uint32_t kt_start = k0 >> 5;
                    if (n_kt == n_kt_tot) {
                        const uint8_t *src_b = (const uint8_t *)(B + (size_t)nt_start * n_kt_tot * X1E_HMX_TILE_ELMS);
                        if (x1e_ptr_in_vtcm(src_b, vtcm_base)) {
                            vtcm_B_exec = src_b;
                        } else {
                            hmx_copy_4t_ctx_t cctx = { vtcm_B, src_b, (size_t)n_nt * n_kt * X1E_HMX_TILE_BYTES };
                            pool_run_fn((cctx.bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &cctx);
                        }
                    } else {
                        for (uint32_t j = 0u; j < n_nt; ++j) {
                            const uint8_t *src_b = (const uint8_t *)(B + ((size_t)(nt_start + j) * n_kt_tot + kt_start) * X1E_HMX_TILE_ELMS);
                            __builtin_memcpy(vtcm_B + (size_t)j * n_kt * X1E_HMX_TILE_BYTES,
                                             src_b, (size_t)n_kt * X1E_HMX_TILE_BYTES);
                        }
                    }
                } else if (prepackedB) {
                    const uint32_t nt_start = n0 >> 5;
                    const uint32_t kt_start = k0 >> 5;
                    if (n_kt == n_kt_tot) {
                        const uint8_t *src_wt = (const uint8_t *)(B + (size_t)nt_start * n_kt_tot * X1E_HMX_TILE_ELMS);
                        if (x1e_ptr_in_vtcm(src_wt, vtcm_base)) {
                            vtcm_B_exec = src_wt;
                        } else {
                            hmx_copy_4t_ctx_t cctx = { vtcm_B, src_wt, (size_t)n_nt * n_kt * X1E_HMX_TILE_BYTES };
                            pool_run_fn((cctx.bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &cctx);
                        }
                    } else {
                        for (uint32_t j = 0u; j < n_nt; ++j) {
                            const uint8_t *src_wt = (const uint8_t *)(B + ((size_t)(nt_start + j) * n_kt_tot + kt_start) * X1E_HMX_TILE_ELMS);
                            __builtin_memcpy(vtcm_B + (size_t)j * n_kt * X1E_HMX_TILE_BYTES,
                                             src_wt, (size_t)n_kt * X1E_HMX_TILE_BYTES);
                        }
                    }
                } else if (!transB) {
                    hmx_pack_bt_rm_ctx_t bctx = { B, (__fp16 *)vtcm_B, N, K, n0, n_cur, k0, k_cur, n_nt, n_kt, ldb };
                    pool_run_fn((n_kt >= 2u || k_cur >= 8u) ? 4u : 1u, hmx_pack_bt_rm_worker, &bctx);
                } else {
                    hmx_pack_trans_ctx_t bctx = { B + k0, (__fp16 *)vtcm_B, N, k_cur, K, n0, n_cur, n_kt };
                    pool_run_fn((n_nt >= 4u) ? 4u : n_nt, hmx_pack_trans_worker, &bctx);
                }

                /* 3. HMX 32x32 MAC */
                X1E_PH_MARK(1);
                const uint32_t hw_relu = (!multi_k && !bias && act == X1E_NPU_ACT_RELU) ? 1u : 0u;
                __fp16 *tile_nc_dst = out_tile_nc ? (C + (((size_t)(n0 >> 5) * n_mt_tot) + (m0 >> 5)) * X1E_HMX_TILE_ELMS) : NULL;
                const uint32_t direct_vtcm_nc = (out_tile_nc && M <= M_blk && !bias && (act == X1E_NPU_ACT_NONE || act == X1E_NPU_ACT_RELU) &&
                                                 (M & 31u) == 0u && (N & 31u) == 0u &&
                                                 x1e_ptr_in_vtcm(tile_nc_dst, vtcm_base)) ? 1u : 0u;
                uint8_t *hmx_dst = direct_vtcm_nc ? (uint8_t *)tile_nc_dst : vtcm_C;
                hmx_exec_tiles_gemm_f16_layout(vtcm_A_exec, vtcm_B_exec, hmx_dst, vtcm_scales, n_mt, n_nt, n_kt, hw_relu, out_tile_nc);
                X1E_PH_MARK(2);

                if (out_tile_nc) {
                    if (!direct_vtcm_nc) {
                        const uint32_t total_vecs = n_nt * n_mt * 16u;
                        const uint32_t post_act = hw_relu ? X1E_NPU_ACT_NONE : act;
                        const uint32_t rem_n = n_cur & 31u;
                        const uint32_t has_tail_n = (rem_n != 0u) ? 1u : 0u;
                        const uint32_t rem_c = m_cur & 31u;
                        if (M <= M_blk && !bias && post_act == X1E_NPU_ACT_NONE && !has_tail_n && rem_c == 0u) {
                            hmx_copy_4t_ctx_t cctx = { (uint8_t *)tile_nc_dst, vtcm_C, (size_t)total_vecs * 128u };
                            pool_run_fn((cctx.bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &cctx);
                        } else {
                            hmx_tile_nc_ep_ctx_t ep = {
                                vtcm_C, C, bias, m0, n0, m_cur, n_cur, n_mt, n_mt_tot, n_nt,
                                has_tail_n, rem_n, bias ? 1u : 0u, post_act
                            };
                            pool_run_fn((n_nt >= 4u) ? 4u : 1u, hmx_tile_nc_ep_worker, &ep);
                        }
                    }
                    X1E_PH_MARK(3);
                } else if (!multi_k) {
                    if (row_unpack) {
                        x1e_convt_unpack_ctx_t uctx = {
                            (const __fp16 *)vtcm_C, C, bias, M, row_h, row_w, row_w_pad, 0u, row_w,
                            m0, m_cur, n0 / row_w_pad, n_cur / row_w_pad, n_nt, hw_relu ? X1E_NPU_ACT_NONE : act
                        };
                        pool_run_fn((m_cur >= 8u) ? 4u : 1u, x1e_convt_unpack_worker, &uctx);
                    } else {
                        hmx_unpack_ctx_t uctx = {
                            (const __fp16 *)vtcm_C, C, bias, bias_per_row,
                            M, N, ldc, m0, m_cur, n0, n_cur, n_nt, hw_relu ? X1E_NPU_ACT_NONE : act
                        };
                        pool_run_fn((m_cur >= 8u) ? 4u : 1u, hmx_unpack_worker, &uctx);
                    }
                    X1E_PH_MARK(3);
                } else if (k0 == 0u) {
                    hmx_unpack_ctx_t uctx = {
                        (const __fp16 *)vtcm_C, C, NULL, 0u,
                        M, N, N, m0, m_cur, n0, n_cur, n_nt, X1E_NPU_ACT_NONE
                    };
                    pool_run_fn((m_cur >= 8u) ? 4u : 1u, hmx_unpack_worker, &uctx);
                } else {
                    hmx_unpack_ctx_t uctx = {
                        (const __fp16 *)vtcm_C, vtcm_C_tmp, NULL, 0u,
                        m_cur, n_cur, n_cur, 0u, m_cur, 0u, n_cur, n_nt, X1E_NPU_ACT_NONE
                    };
                    pool_run_fn((m_cur >= 8u) ? 4u : 1u, hmx_unpack_worker, &uctx);
                    for (uint32_t r = 0u; r < m_cur; ++r) {
                        __fp16 *dst_r = C + (size_t)(m0 + r) * N + n0;
                        const __fp16 *add_r = vtcm_C_tmp + (size_t)r * n_cur;
                        for (uint32_t c = 0u; c < n_cur; ++c) {
                            float s = (float)dst_r[c] + (float)add_r[c];
                            if (is_last_k) {
                                if (bias) s += (float)bias[bias_per_row ? (m0 + r) : (n0 + c)];
                                if (act != X1E_NPU_ACT_NONE) s = x1e_apply_act(s, act);
                            }
                            dst_r[c] = (__fp16)s;
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static inline int x1e_hmx_gemm_f16_ex(uint8_t *vtcm_base, uint32_t scratch_cap, x1e_pool_run_fn_t pool_run_fn,
                                      uint32_t M, uint32_t N, uint32_t K, uint32_t flags,
                                      const __fp16 *A, const __fp16 *B, const __fp16 *bias,
                                      uint32_t bias_per_row, __fp16 *C, uint32_t row_h, uint32_t row_w) {
    return x1e_hmx_gemm_f16_core(vtcm_base, scratch_cap, pool_run_fn, M, N, K, flags, A, B, bias, bias_per_row,
                                 C, row_h, row_w, N, N);
}

static inline int x1e_hmx_gemm_f16(uint8_t *vtcm_base, uint32_t scratch_cap, x1e_pool_run_fn_t pool_run_fn,
                                   uint32_t M, uint32_t N, uint32_t K, uint32_t flags,
                                   const __fp16 *A, const __fp16 *B, const __fp16 *bias,
                                   uint32_t bias_per_row, __fp16 *C) {
    return x1e_hmx_gemm_f16_ex(vtcm_base, scratch_cap, pool_run_fn, M, N, K, flags, A, B, bias, bias_per_row, C, 1u, N);
}

/* ==================== HMX Conv2D (1x1 Direct + VTCM im2col + 3x3 HMX) ==================== */

typedef struct {
    const __fp16 *in;
    __fp16       *tiles_A;
    __fp16       *tid_scratch; /* 4 threads * 4096 __fp16 = 32KB inside VTCM scratch */
    uint32_t      nhwc;
    uint32_t      N_batch, C_in, H_in, W_in, KH, KW, stride_h, stride_w, pad_h, pad_w, dil_h, dil_w;
    uint32_t      H_out, W_out, P_start, P_cur, K_col, n_kt;
} hmx_im2col_pack_ctx_t;

/* Cold: only NHWC / prepacked-weight KxK convs reach the generic im2col path. */
static __attribute__((minsize)) void hmx_im2col_pack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_im2col_pack_ctx_t *p = (const hmx_im2col_pack_ctx_t *)vctx;
    const uint32_t P_pad = (p->P_cur + 31u) & ~31u;
    const uint32_t pairs = P_pad >> 1;
    const uint32_t chunk = (pairs + nt - 1u) / nt;
    const uint32_t ps = tid * chunk;
    uint32_t pe = ps + chunk;
    if (pe > pairs) pe = pairs;

    const uint32_t HW_out = p->H_out * p->W_out;
    const uint32_t HW_in  = p->H_in * p->W_in;
    const uint32_t K_pad  = p->n_kt * 32u;
    __fp16 *row0_buf = p->tid_scratch + (size_t)tid * 4096u;
    __fp16 *row1_buf = row0_buf + 2048u;
    const uint32_t row_cap = (K_pad <= 2048u) ? K_pad : 2048u;

    for (uint32_t rp = ps; rp < pe; ++rp) {
        const uint32_t l0 = rp * 2u, l1 = l0 + 1u;
        const uint32_t mt = rp >> 4, rvec = rp & 15u;
        HVX_Vector *dst_row_tiles = (HVX_Vector *)(p->tiles_A + (size_t)mt * p->n_kt * X1E_HMX_TILE_ELMS);

        if (p->nhwc && (p->C_in & 63u) == 0u) {
            const HVX_Vector vzero = Q6_V_vzero();
            const uint32_t gp0 = p->P_start + l0, gp1 = p->P_start + l1;
            const uint32_t v0_en = (l0 < p->P_cur) ? 1u : 0u;
            const uint32_t v1_en = (l1 < p->P_cur) ? 1u : 0u;
            const uint32_t nb0 = gp0 / HW_out, rem0 = gp0 % HW_out, oh0 = rem0 / p->W_out, ow0 = rem0 % p->W_out;
            const uint32_t nb1 = gp1 / HW_out, rem1 = gp1 % HW_out, oh1 = rem1 / p->W_out, ow1 = rem1 % p->W_out;
            const __fp16 *in_b0 = p->in + (size_t)nb0 * HW_in * p->C_in;
            const __fp16 *in_b1 = p->in + (size_t)nb1 * HW_in * p->C_in;
            const uint32_t c_vecs = p->C_in >> 6;
            uint32_t kt = 0u;
            for (uint32_t kh = 0u; kh < p->KH; ++kh) {
                const int32_t ih0 = (int32_t)(oh0 * p->stride_h + kh * p->dil_h) - (int32_t)p->pad_h;
                const int32_t ih1 = (int32_t)(oh1 * p->stride_h + kh * p->dil_h) - (int32_t)p->pad_h;
                const uint32_t h0_ok = v0_en && ih0 >= 0 && (uint32_t)ih0 < p->H_in;
                const uint32_t h1_ok = v1_en && ih1 >= 0 && (uint32_t)ih1 < p->H_in;
                for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                    const int32_t iw0 = (int32_t)(ow0 * p->stride_w + kw * p->dil_w) - (int32_t)p->pad_w;
                    const int32_t iw1 = (int32_t)(ow1 * p->stride_w + kw * p->dil_w) - (int32_t)p->pad_w;
                    const __fp16 *s0 = (h0_ok && iw0 >= 0 && (uint32_t)iw0 < p->W_in) ? (in_b0 + ((size_t)ih0 * p->W_in + (uint32_t)iw0) * p->C_in) : NULL;
                    const __fp16 *s1 = (h1_ok && iw1 >= 0 && (uint32_t)iw1 < p->W_in) ? (in_b1 + ((size_t)ih1 * p->W_in + (uint32_t)iw1) * p->C_in) : NULL;
                    for (uint32_t cv = 0u; cv < c_vecs; ++cv) {
                        HVX_Vector v0 = s0 ? hvx_loadu_masked_f16(s0 + cv * 64u, 64u) : vzero;
                        HVX_Vector v1 = s1 ? hvx_loadu_masked_f16(s1 + cv * 64u, 64u) : vzero;
                        HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
                        dst_row_tiles[(size_t)(kt + 0u) * 16u + rvec] = Q6_V_lo_W(vp);
                        dst_row_tiles[(size_t)(kt + 1u) * 16u + rvec] = Q6_V_hi_W(vp);
                        kt += 2u;
                    }
                }
            }
            for (; kt < p->n_kt; ++kt) dst_row_tiles[(size_t)kt * 16u + rvec] = vzero;
            continue;
        }

        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            const uint32_t l = (pass == 0u) ? l0 : l1;
            __fp16 *rb = (pass == 0u) ? row0_buf : row1_buf;
            if (l >= p->P_cur) {
                __builtin_memset(rb, 0, (size_t)row_cap * 2u);
                continue;
            }
            const uint32_t gp = p->P_start + l;
            const uint32_t nb = gp / HW_out;
            const uint32_t rem = gp % HW_out;
            const uint32_t oh = rem / p->W_out;
            const uint32_t ow = rem % p->W_out;

            if (!p->nhwc) {
                /* NCHW: K_col = C_in * KH * KW */
                const __fp16 *in_b = p->in + (size_t)nb * p->C_in * HW_in;
                uint32_t k = 0u;
                for (uint32_t ic = 0u; ic < p->C_in; ++ic) {
                    const __fp16 *in_c = in_b + (size_t)ic * HW_in;
                    for (uint32_t kh = 0u; kh < p->KH; ++kh) {
                        const int32_t ih = (int32_t)(oh * p->stride_h + kh * p->dil_h) - (int32_t)p->pad_h;
                        const __fp16 *in_r = (ih >= 0 && (uint32_t)ih < p->H_in) ? (in_c + (size_t)ih * p->W_in) : NULL;
                        for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                            const int32_t iw = (int32_t)(ow * p->stride_w + kw * p->dil_w) - (int32_t)p->pad_w;
                            rb[k++] = (in_r && iw >= 0 && (uint32_t)iw < p->W_in) ? in_r[iw] : (__fp16)0.0f;
                        }
                    }
                }
                for (; k < row_cap; ++k) rb[k] = (__fp16)0.0f;
            } else {
                /* NHWC: K_col = KH * KW * C_in -> contiguous C_in slice per (kh, kw) */
                const __fp16 *in_b = p->in + (size_t)nb * HW_in * p->C_in;
                uint32_t k = 0u;
                for (uint32_t kh = 0u; kh < p->KH; ++kh) {
                    const int32_t ih = (int32_t)(oh * p->stride_h + kh * p->dil_h) - (int32_t)p->pad_h;
                    for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                        const int32_t iw = (int32_t)(ow * p->stride_w + kw * p->dil_w) - (int32_t)p->pad_w;
                        if (ih >= 0 && (uint32_t)ih < p->H_in && iw >= 0 && (uint32_t)iw < p->W_in) {
                            __builtin_memcpy(rb + k, in_b + ((size_t)ih * p->W_in + (uint32_t)iw) * p->C_in, (size_t)p->C_in * 2u);
                        } else {
                            __builtin_memset(rb + k, 0, (size_t)p->C_in * 2u);
                        }
                        k += p->C_in;
                    }
                }
                for (; k < row_cap; ++k) rb[k] = (__fp16)0.0f;
            }
        }

        for (uint32_t k = 0u; k < K_pad; k += 64u) {
            HVX_Vector v0 = *(const HVX_Vector *)(row0_buf + k);
            HVX_Vector v1 = *(const HVX_Vector *)(row1_buf + k);
            HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
            const uint32_t kt = k >> 5;
            dst_row_tiles[(size_t)(kt + 0u) * 16u + rvec] = Q6_V_lo_W(vp);
            if ((kt + 1u) < p->n_kt) dst_row_tiles[(size_t)(kt + 1u) * 16u + rvec] = Q6_V_hi_W(vp);
        }
    }
}

/* ---------- NCHW conv in "transposed" orientation: C[Co, pix] = W[Co, K] x im2col^T[K, pix] ----------
 * B (N axis = output pixels) is tiled per output row: each row owns Wo_pad = roundup(Wo, 32) columns,
 * so the gather for a fixed k=(ic,kh,kw) is a contiguous (stride 1) or 2:1-decimated (stride 2) slice
 * of one input row, and C rows are directly NCHW output rows (no transpose scatter). */

/* Load n (1..64) fp16 starting at p; lanes >= n are unspecified. Never touches a 128B block that
 * holds no requested element, so it cannot fault past the end of a buffer. */
static inline HVX_Vector x1e_ld_span_f16(const __fp16 *p, uint32_t n) {
    const uintptr_t a = (uintptr_t)p & ~(uintptr_t)127u;
    const uint32_t off = (uint32_t)((uintptr_t)p & 127u);
    const HVX_Vector v0 = *(const HVX_Vector *)a;
    const HVX_Vector v1 = (off + 2u * n > 128u) ? *(const HVX_Vector *)(a + 128u) : v0;
    return Q6_V_valign_VVR(v1, v0, off);
}

/* 64 output pixels ow0..ow0+63 of input row `row` (W_in wide) at tap offset off = kw*dil - pad.
 * Lanes with ow >= n_valid or iw outside [0, W_in) are zero. */
static __attribute__((noinline)) HVX_Vector x1e_conv_row_gather(const __fp16 *row, uint32_t W_in, uint32_t stride,
                                             int32_t ow0, int32_t off, uint32_t n_valid) {
    const HVX_Vector vzero = Q6_V_vzero();
    const int32_t iw0 = ow0 * (int32_t)stride + off;
    /* leading lanes with iw < 0 */
    /* Hexagon has no integer divider: strides 1/2 use shifts, others fall back to '/' */
    uint32_t lead = 0u;
    if (iw0 < 0) lead = (stride == 1u) ? (uint32_t)(-iw0) : (stride == 2u) ? (uint32_t)((-iw0 + 1) >> 1)
                                       : (uint32_t)((-iw0 + (int32_t)stride - 1) / (int32_t)stride);
    if (lead >= n_valid) return vzero;
    const int32_t s = iw0 + (int32_t)(lead * stride);
    if (s >= (int32_t)W_in) return vzero;
    uint32_t cnt = n_valid - lead;
    const uint32_t rem_w = W_in - (uint32_t)s;
    const uint32_t avail = (stride == 1u) ? rem_w : (stride == 2u) ? ((rem_w + 1u) >> 1) : ((rem_w + stride - 1u) / stride);
    if (cnt > avail) cnt = avail;
    HVX_Vector v;
    if (stride == 1u) {
        v = x1e_ld_span_f16(row + s, cnt);
    } else if (stride == 2u) {
        const uint32_t span = 2u * (cnt - 1u) + 1u;
        const HVX_Vector a = x1e_ld_span_f16(row + s, span >= 64u ? 64u : span);
        const HVX_Vector b = (span > 64u) ? x1e_ld_span_f16(row + s + 64, span - 64u) : vzero;
        v = Q6_V_lo_W(Q6_W_vdeal_VVR(b, a, -2));
    } else {
        __fp16 tmp[64] __attribute__((aligned(128)));
        for (uint32_t i = 0u; i < cnt; ++i) tmp[i] = row[(uint32_t)s + i * stride];
        v = *(const HVX_Vector *)tmp;
    }
    if (cnt < 64u) v = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * cnt), v, vzero);
    if (lead) v = Q6_V_vlalign_VVR(v, vzero, 2u * lead);
    return v;
}

typedef struct {
    const __fp16 *in;
    __fp16       *tiles_B;
    uint32_t      C_in, H_in, W_in, KH, KW, stride_h, stride_w, pad_h, pad_w, dil_h, dil_w;
    uint32_t      H_out, W_out, Wo_pad, ow0, w_cur, row0, n_rows, K_col, n_kt;
    uint32_t      C_batch; /* channels per batch image in `in` (>= C_in when `in` points inside a group) */
    const uint32_t *ktab;  /* per k: [0] = ic*HW_in, [1] = (dh << 16) | (dw & 0xFFFF), dh/dw = tap - pad */
} x1e_convt_bpack_ctx_t;

/* Build the per-k tap table without divisions (k = (ic*KH + kh)*KW + kw). */
static inline void x1e_convt_build_ktab(uint32_t *tab, uint32_t C_in, uint32_t HW_in, uint32_t KH, uint32_t KW,
                                        uint32_t dil_h, uint32_t dil_w, uint32_t pad_h, uint32_t pad_w) {
    uint32_t k = 0u;
    for (uint32_t ic = 0u; ic < C_in; ++ic)
        for (uint32_t kh = 0u; kh < KH; ++kh)
            for (uint32_t kw = 0u; kw < KW; ++kw, ++k) {
                const int32_t dh = (int32_t)(kh * dil_h) - (int32_t)pad_h;
                const int32_t dw = (int32_t)(kw * dil_w) - (int32_t)pad_w;
                tab[2u * k] = ic * HW_in;
                tab[2u * k + 1u] = ((uint32_t)(dh & 0xFFFF) << 16) | (uint32_t)(dw & 0xFFFF);
            }
}

static void x1e_convt_1x1_s2_bpack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_convt_bpack_ctx_t *p = (const x1e_convt_bpack_ctx_t *)vctx;
    const uint32_t kpairs = p->n_kt * 16u;
    const uint32_t items = p->n_rows * kpairs;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t is = tid * chunk;
    uint32_t ie = is + chunk;
    if (ie > items) ie = items;
    if (is >= ie) return;
    const uint32_t HW_in = p->H_in * p->W_in;
    const uint32_t nt_per_row = p->Wo_pad >> 5;
    const HVX_Vector vzero = Q6_V_vzero();

    uint32_t r = is / kpairs, kp = is - r * kpairs;
    uint32_t row_r = 0xFFFFFFFFu;
    uint32_t ih = 0u;
    const __fp16 *in_b = p->in;
    for (uint32_t it = is; it < ie; ++it) {
        if (r != row_r) {
            const uint32_t g = p->row0 + r;
            const uint32_t nb = g / p->H_out, oh = g - nb * p->H_out;
            in_b = p->in + (size_t)nb * p->C_batch * HW_in;
            ih = oh * p->stride_h;
            row_r = r;
        }
        const uint32_t kt = kp >> 4, kvec = kp & 15u;
        const uint32_t ic0 = kp * 2u, ic1 = ic0 + 1u;
        if (ic0 >= p->K_col || ih >= p->H_in) {
            for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                const uint32_t ntile = r * nt_per_row + (c >> 5);
                ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = vzero;
                if (c + 32u < p->Wo_pad)
                    ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = vzero;
            }
        } else {
            const __fp16 *r0 = in_b + (size_t)ic0 * HW_in + (size_t)ih * p->W_in;
            const __fp16 *r1 = (ic1 < p->K_col) ? (r0 + HW_in) : NULL;
            for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                const uint32_t nv = (c < p->w_cur) ? ((p->w_cur - c >= 64u) ? 64u : (p->w_cur - c)) : 0u;
                HVX_Vector s0 = vzero, s1 = vzero;
                if (nv > 0u) {
                    const uint32_t in_col = (p->ow0 + c) * 2u;
                    const uint32_t need_in = (nv - 1u) * 2u + 1u;
                    const uint32_t avail = (in_col < p->W_in) ? (p->W_in - in_col) : 0u;
                    const uint32_t n_rd = (need_in < avail) ? need_in : avail;
                    if (n_rd > 0u) {
                        HVX_Vector a0 = (n_rd >= 64u) ? *(const HVX_UVector *)(r0 + in_col) : x1e_ld_span_f16(r0 + in_col, n_rd);
                        HVX_Vector a1 = (n_rd > 64u) ? ((n_rd >= 128u) ? *(const HVX_UVector *)(r0 + in_col + 64u) : x1e_ld_span_f16(r0 + in_col + 64u, n_rd - 64u)) : vzero;
                        s0 = Q6_V_lo_W(Q6_W_vdeal_VVR(a1, a0, -2));
                        if (nv < 64u) s0 = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * nv), s0, vzero);
                        if (r1) {
                            HVX_Vector b0 = (n_rd >= 64u) ? *(const HVX_UVector *)(r1 + in_col) : x1e_ld_span_f16(r1 + in_col, n_rd);
                            HVX_Vector b1 = (n_rd > 64u) ? ((n_rd >= 128u) ? *(const HVX_UVector *)(r1 + in_col + 64u) : x1e_ld_span_f16(r1 + in_col + 64u, n_rd - 64u)) : vzero;
                            s1 = Q6_V_lo_W(Q6_W_vdeal_VVR(b1, b0, -2));
                            if (nv < 64u) s1 = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * nv), s1, vzero);
                        }
                    }
                }
                const HVX_VectorPair vp = Q6_W_vshuff_VVR(s1, s0, -2);
                const uint32_t ntile = r * nt_per_row + (c >> 5);
                ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_lo_W(vp);
                if (c + 32u < p->Wo_pad)
                    ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_hi_W(vp);
            }
        }
        if (++kp == kpairs) { kp = 0u; ++r; }
    }
}

/* Fallback only (stride > 2 or dilation): kept small, the row-buffered pack is the hot path. */
static __attribute__((minsize)) void x1e_convt_bpack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_convt_bpack_ctx_t *p = (const x1e_convt_bpack_ctx_t *)vctx;
    const uint32_t kpairs = p->n_kt * 16u;
    const uint32_t items = p->n_rows * kpairs;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t is = tid * chunk;
    uint32_t ie = is + chunk;
    if (ie > items) ie = items;
    if (is >= ie) return;
    const uint32_t HW_in = p->H_in * p->W_in;
    const uint32_t nt_per_row = p->Wo_pad >> 5;
    const HVX_Vector vzero = Q6_V_vzero();

    uint32_t r = is / kpairs, kp = is - r * kpairs;   /* walked incrementally below */
    uint32_t row_r = 0xFFFFFFFFu;
    int32_t ih_base = 0;
    const __fp16 *in_b = p->in;
    for (uint32_t it = is; it < ie; ++it) {
        if (r != row_r) {
            const uint32_t g = p->row0 + r;            /* global output row = nb*H_out + oh */
            const uint32_t nb = g / p->H_out, oh = g - nb * p->H_out;
            in_b = p->in + (size_t)nb * p->C_batch * HW_in;
            ih_base = (int32_t)(oh * p->stride_h);
            row_r = r;
        }
        const __fp16 *srow[2];
        int32_t soff[2];
        for (uint32_t q = 0u; q < 2u; ++q) {
            const uint32_t k = kp * 2u + q;
            srow[q] = NULL; soff[q] = 0;
            if (k >= p->K_col) continue;
            const uint32_t t1 = p->ktab[2u * k + 1u];
            const int32_t ih = ih_base + (int32_t)(int16_t)(t1 >> 16);
            if (ih < 0 || (uint32_t)ih >= p->H_in) continue;
            srow[q] = in_b + p->ktab[2u * k] + (size_t)ih * p->W_in;
            soff[q] = (int32_t)(int16_t)(t1 & 0xFFFFu);
        }
        const uint32_t kt = kp >> 4, kvec = kp & 15u;
        const uint32_t sw = p->stride_w;
        for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
            const uint32_t nv = (c < p->w_cur) ? ((p->w_cur - c >= 64u) ? 64u : (p->w_cur - c)) : 0u;
            const HVX_Vector v0 = (srow[0] && nv) ? x1e_conv_row_gather(srow[0], p->W_in, sw, (int32_t)(p->ow0 + c), soff[0], nv) : vzero;
            const HVX_Vector v1 = (srow[1] && nv) ? x1e_conv_row_gather(srow[1], p->W_in, sw, (int32_t)(p->ow0 + c), soff[1], nv) : vzero;
            const HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
            const uint32_t ntile = r * nt_per_row + (c >> 5);
            ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_lo_W(vp);
            if (c + 32u < p->Wo_pad)
                ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_hi_W(vp);
        }
        if (++kp == kpairs) { kp = 0u; ++r; }
    }
}

/* Row-buffered B pack (stride 1 or 2, dilation 1). K is ordered (ic, kh, kw) with KW padded to
 * an even KW_e (extra taps have zero weights), so each HMX k-pair = taps (2j, 2j+1) of ONE
 * source row. Each source row is copied once into a zero-padded per-thread VTCM line buffer
 * (buffer index = input col + pad_w), after which every tap is a plain unaligned load: no edge
 * branches, no per-tap call. Stride 2: one 128-element load + vdeal yields both taps of a pair.
 * Lanes for output cols >= W_out read finite buffer data and only feed discarded C columns. */
typedef struct {
    const __fp16 *in;
    __fp16       *tiles_B;
    __fp16       *linebuf;     /* nt * buf_len fp16, 128B aligned */
    uint32_t      buf_len;     /* elements per thread buffer */
    uint32_t      C_batch, H_in, W_in, KH, KW, KW_e, stride_h, stride_w, pad_h, pad_w;
    uint32_t      H_out, Wo_pad, ow0, row0, n_rows, ci_cur, n_kt;
} x1e_convt_rowpack_ctx_t;

static __attribute__((noinline, minsize)) void x1e_convt_rowpack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_convt_rowpack_ctx_t *p = (const x1e_convt_rowpack_ctx_t *)vctx;
    const HVX_Vector vzero = Q6_V_vzero();
    const uint32_t nt_per_row = p->Wo_pad >> 5;
    const uint32_t n_nt = p->n_rows * nt_per_row;
    const uint32_t HW_in = p->H_in * p->W_in;
    const uint32_t sw = p->stride_w;
    const uint32_t npairs = p->KW_e >> 1;

    /* k-pairs past the real K (up to n_kt*16) must be zero: A is zero there, but 0 * garbage
     * could be NaN. Tiles are split round-robin across threads. */
    const uint32_t kp_real = (p->ci_cur * p->KH * p->KW_e) >> 1;
    for (uint32_t t = tid; t < n_nt; t += nt) {
        HVX_Vector *tb = (HVX_Vector *)(p->tiles_B + (size_t)t * p->n_kt * X1E_HMX_TILE_ELMS);
        for (uint32_t kp = kp_real; kp < p->n_kt * 16u; ++kp) tb[kp] = vzero;
    }

    const uint32_t items = p->n_rows * p->ci_cur * p->KH;
    /* Fast row-reuse path for stride_h == 1, pad_h == 1, KH == 3, KW == 3, n_rows >= 2:
     * split by input channel across threads and load each input row ih ONCE instead of 3x. */
    if (p->KH == 3u && p->KW == 3u && p->stride_h == 1u && p->pad_h == 1u &&
        sw == 1u && p->n_rows >= 2u && p->ci_cur >= 8u &&
        (p->row0 % p->H_out) + p->n_rows <= p->H_out) {
        const uint32_t c_chunk = (p->ci_cur + nt - 1u) / nt;
        const uint32_t ic0 = tid * c_chunk;
        uint32_t ic1 = ic0 + c_chunk;
        if (ic1 > p->ci_cur) ic1 = p->ci_cur;
        const uint32_t nb = p->row0 / p->H_out;
        const uint32_t oh0 = p->row0 - nb * p->H_out;
        const int32_t ih_min = (int32_t)oh0 - 1;
        const int32_t ih_max = (int32_t)(oh0 + p->n_rows) + 1;
        const uint32_t direct_reg = (p->W_in <= 62u && p->ow0 == 0u && p->Wo_pad <= 64u && p->pad_w == 1u) ? 1u : 0u;
        if (direct_reg) {
            const HVX_VectorPred qw = Q6_Q_vsetq_R(2u * p->W_in);
            for (uint32_t ic = ic0; ic < ic1; ++ic) {
                const __fp16 *in_c = p->in + ((size_t)nb * p->C_batch + ic) * HW_in;
                for (int32_t ih = ih_min; ih < ih_max; ++ih) {
                    const int oob = (ih < 0 || (uint32_t)ih >= p->H_in);
                    if (oob) {
                        for (uint32_t kh = 0u; kh < 3u; ++kh) {
                            const int32_t r = ih + 1 - (int32_t)kh - (int32_t)oh0;
                            if (r < 0 || (uint32_t)r >= p->n_rows) continue;
                            const uint32_t ntile0 = (uint32_t)r * nt_per_row;
                            const uint32_t kp0 = ((ic * 3u + kh) * p->KW_e) >> 1;
                            for (uint32_t j = 0u; j < npairs; ++j) {
                                const uint32_t kp = kp0 + j, kt = kp >> 4, kvec = kp & 15u;
                                for (uint32_t t = 0u; t < nt_per_row; ++t)
                                    ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile0 + t) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = vzero;
                            }
                        }
                        continue;
                    }
                    const __fp16 *src = in_c + (size_t)(uint32_t)ih * p->W_in;
                    HVX_Vector a1 = x1e_ld_span_f16(src, p->W_in);
                    a1 = Q6_V_vmux_QVV(qw, a1, vzero);
                    const HVX_Vector a0 = Q6_V_vlalign_VVR(a1, vzero, 2u);
                    const HVX_Vector a2 = Q6_V_valign_VVR(vzero, a1, 2u);
                    const HVX_VectorPair vp0 = Q6_W_vshuff_VVR(a1, a0, -2);
                    const HVX_VectorPair vp1 = Q6_W_vshuff_VVR(vzero, a2, -2);
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t r = ih + 1 - (int32_t)kh - (int32_t)oh0;
                        if (r < 0 || (uint32_t)r >= p->n_rows) continue;
                        const uint32_t ntile0 = (uint32_t)r * nt_per_row;
                        const uint32_t kp0 = ((ic * 3u + kh) * p->KW_e) >> 1;
                        const uint32_t kt0 = kp0 >> 4, kv0 = kp0 & 15u;
                        const uint32_t kt1 = (kp0 + 1u) >> 4, kv1 = (kp0 + 1u) & 15u;
                        ((HVX_Vector *)(p->tiles_B + ((size_t)ntile0 * p->n_kt + kt0) * X1E_HMX_TILE_ELMS))[kv0] = Q6_V_lo_W(vp0);
                        ((HVX_Vector *)(p->tiles_B + ((size_t)ntile0 * p->n_kt + kt1) * X1E_HMX_TILE_ELMS))[kv1] = Q6_V_lo_W(vp1);
                        if (32u < p->Wo_pad) {
                            ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile0 + 1u) * p->n_kt + kt0) * X1E_HMX_TILE_ELMS))[kv0] = Q6_V_hi_W(vp0);
                            ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile0 + 1u) * p->n_kt + kt1) * X1E_HMX_TILE_ELMS))[kv1] = Q6_V_hi_W(vp1);
                        }
                    }
                }
            }
            return;
        }
        __fp16 *buf = p->linebuf + (size_t)tid * p->buf_len;
        *(HVX_Vector *)buf = vzero;
        for (uint32_t ic = ic0; ic < ic1; ++ic) {
            const __fp16 *in_c = p->in + ((size_t)nb * p->C_batch + ic) * HW_in;
            for (int32_t ih = ih_min; ih < ih_max; ++ih) {
                const int oob = (ih < 0 || (uint32_t)ih >= p->H_in);
                if (oob) {
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t r = ih + 1 - (int32_t)kh - (int32_t)oh0;
                        if (r < 0 || (uint32_t)r >= p->n_rows) continue;
                        const uint32_t ntile0 = (uint32_t)r * nt_per_row;
                        const uint32_t kp0 = ((ic * 3u + kh) * p->KW_e) >> 1;
                        for (uint32_t j = 0u; j < npairs; ++j) {
                            const uint32_t kp = kp0 + j, kt = kp >> 4, kvec = kp & 15u;
                            for (uint32_t t = 0u; t < nt_per_row; ++t)
                                ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile0 + t) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = vzero;
                        }
                    }
                    continue;
                }
                {
                    const __fp16 *src = in_c + (size_t)(uint32_t)ih * p->W_in;
                    __fp16 *dst = buf + p->pad_w;
                    uint32_t i = 0u;
                    for (; i + 64u <= p->W_in; i += 64u) *(HVX_UVector *)(dst + i) = *(const HVX_UVector *)(src + i);
                    if (i < p->W_in) *(HVX_UVector *)(dst + i) = x1e_ld_span_f16(src + i, p->W_in - i);
                    *(HVX_UVector *)(dst + p->W_in) = vzero;
                }
                for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                    const __fp16 *brow = buf + p->ow0 + c;
                    const HVX_Vector a0 = *(const HVX_UVector *)(brow);
                    const HVX_Vector a1 = *(const HVX_UVector *)(brow + 1u);
                    const HVX_Vector a2 = *(const HVX_UVector *)(brow + 2u);
                    const HVX_VectorPair vp0 = Q6_W_vshuff_VVR(a1, a0, -2);
                    const HVX_VectorPair vp1 = Q6_W_vshuff_VVR(vzero, a2, -2);
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t r = ih + 1 - (int32_t)kh - (int32_t)oh0;
                        if (r < 0 || (uint32_t)r >= p->n_rows) continue;
                        const uint32_t ntile = (uint32_t)r * nt_per_row + (c >> 5);
                        const uint32_t kp0 = ((ic * 3u + kh) * p->KW_e) >> 1;
                        const uint32_t kt0 = kp0 >> 4, kv0 = kp0 & 15u;
                        const uint32_t kt1 = (kp0 + 1u) >> 4, kv1 = (kp0 + 1u) & 15u;
                        ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt0) * X1E_HMX_TILE_ELMS))[kv0] = Q6_V_lo_W(vp0);
                        ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt1) * X1E_HMX_TILE_ELMS))[kv1] = Q6_V_lo_W(vp1);
                        if (c + 32u < p->Wo_pad) {
                            ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt0) * X1E_HMX_TILE_ELMS))[kv0] = Q6_V_hi_W(vp0);
                            ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt1) * X1E_HMX_TILE_ELMS))[kv1] = Q6_V_hi_W(vp1);
                        }
                    }
                }
            }
        }
        return;
    }

    if (p->KH == 3u && p->KW == 3u && p->stride_h == 2u && p->pad_h == 1u && p->pad_w == 1u &&
        sw == 2u && p->n_rows >= 2u && p->ci_cur >= 4u &&
        (p->row0 % p->H_out) + p->n_rows <= p->H_out) {
        __fp16 *buf = p->linebuf + (size_t)tid * p->buf_len;
        *(HVX_Vector *)buf = vzero;
        const uint32_t c_chunk = (p->ci_cur + nt - 1u) / nt;
        const uint32_t ic0 = tid * c_chunk;
        uint32_t ic1 = ic0 + c_chunk;
        if (ic1 > p->ci_cur) ic1 = p->ci_cur;
        const uint32_t nb = p->row0 / p->H_out;
        const uint32_t oh0 = p->row0 - nb * p->H_out;
        const int32_t ih_min = (int32_t)(2u * oh0) - 1;
        const int32_t ih_max = (int32_t)(2u * (oh0 + p->n_rows - 1u)) + 1;
        for (uint32_t ic = ic0; ic < ic1; ++ic) {
            const __fp16 *in_c = p->in + ((size_t)nb * p->C_batch + ic) * HW_in;
            for (int32_t ih = ih_min; ih <= ih_max; ++ih) {
                int32_t rs[2]; uint32_t khs[2]; uint32_t n_pairs = 0u;
                if ((ih & 1) == 0) {
                    int32_t r = (ih >> 1) - (int32_t)oh0;
                    if (r >= 0 && (uint32_t)r < p->n_rows) { rs[0] = r; khs[0] = 1u; n_pairs = 1u; }
                } else {
                    int32_t r0 = ((ih - 1) >> 1) - (int32_t)oh0;
                    if (r0 >= 0 && (uint32_t)r0 < p->n_rows) { rs[n_pairs] = r0; khs[n_pairs] = 2u; ++n_pairs; }
                    int32_t r1 = ((ih + 1) >> 1) - (int32_t)oh0;
                    if (r1 >= 0 && (uint32_t)r1 < p->n_rows) { rs[n_pairs] = r1; khs[n_pairs] = 0u; ++n_pairs; }
                }
                if (n_pairs == 0u) continue;
                if (ih < 0 || (uint32_t)ih >= p->H_in) {
                    for (uint32_t pk = 0u; pk < n_pairs; ++pk) {
                        const uint32_t ntile0 = (uint32_t)rs[pk] * nt_per_row;
                        const uint32_t kp0 = ((ic * 3u + khs[pk]) * p->KW_e) >> 1;
                        for (uint32_t j = 0u; j < npairs; ++j) {
                            const uint32_t kp = kp0 + j, kt = kp >> 4, kvec = kp & 15u;
                            for (uint32_t t = 0u; t < nt_per_row; ++t)
                                ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile0 + t) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = vzero;
                        }
                    }
                    continue;
                }
                {
                    const __fp16 *src = in_c + (size_t)(uint32_t)ih * p->W_in;
                    __fp16 *dst = buf + 1u;
                    uint32_t i = 0u;
                    for (; i + 64u <= p->W_in; i += 64u) *(HVX_UVector *)(dst + i) = *(const HVX_UVector *)(src + i);
                    if (i < p->W_in) *(HVX_UVector *)(dst + i) = x1e_ld_span_f16(src + i, p->W_in - i);
                    *(HVX_UVector *)(dst + p->W_in) = vzero;
                    *(HVX_UVector *)(dst + p->W_in + 64u) = vzero;
                }
                for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                    const uint32_t qoff = 2u * (p->ow0 + c);
                    const __fp16 *q = buf + qoff;
                    const HVX_VectorPair d = Q6_W_vdeal_VVR(*(const HVX_UVector *)(q + 64u),
                                                            *(const HVX_UVector *)q, -2);
                    const HVX_Vector v_even = Q6_V_lo_W(d);
                    const HVX_Vector v_odd = Q6_V_hi_W(d);
                    uint16_t e64 = 0u;
                    if (qoff + 128u < 1u + p->W_in) __builtin_memcpy(&e64, q + 128u, 2u);
                    const HVX_Vector v_even2 = Q6_V_valign_VVR(Q6_V_vsplat_R(((uint32_t)e64 << 16) | e64), v_even, 2u);
                    const HVX_VectorPair vp0 = Q6_W_vshuff_VVR(v_odd, v_even, -2);
                    const HVX_VectorPair vp1 = Q6_W_vshuff_VVR(vzero, v_even2, -2);
                    for (uint32_t pk = 0u; pk < n_pairs; ++pk) {
                        const uint32_t ntile = (uint32_t)rs[pk] * nt_per_row + (c >> 5);
                        const uint32_t kp0 = ((ic * 3u + khs[pk]) * p->KW_e) >> 1;
                        const uint32_t kt0 = kp0 >> 4, kv0 = kp0 & 15u;
                        const uint32_t kt1 = (kp0 + 1u) >> 4, kv1 = (kp0 + 1u) & 15u;
                        ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt0) * X1E_HMX_TILE_ELMS))[kv0] = Q6_V_lo_W(vp0);
                        ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt1) * X1E_HMX_TILE_ELMS))[kv1] = Q6_V_lo_W(vp1);
                        if (c + 32u < p->Wo_pad) {
                            ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt0) * X1E_HMX_TILE_ELMS))[kv0] = Q6_V_hi_W(vp0);
                            ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt1) * X1E_HMX_TILE_ELMS))[kv1] = Q6_V_hi_W(vp1);
                        }
                    }
                }
            }
        }
        return;
    }

    __fp16 *buf = p->linebuf + (size_t)tid * p->buf_len;
    for (uint32_t i = 0u; i < p->buf_len; i += 64u) *(HVX_Vector *)(buf + i) = vzero;

    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t is = tid * chunk;
    uint32_t ie = is + chunk;
    if (ie > items) ie = items;
    if (is >= ie) return;

    /* decode `is` once; then advance (kh, ic, r) without dividing */
    const uint32_t per_r = p->ci_cur * p->KH;
    uint32_t r = is / per_r, rem = is - r * per_r;
    uint32_t ic = rem / p->KH, kh = rem - ic * p->KH;
    uint32_t g = p->row0 + r;
    uint32_t nb = g / p->H_out, oh = g - nb * p->H_out;

    for (uint32_t it = is; it < ie; ++it) {
        const int32_t ih = (int32_t)(oh * p->stride_h + kh) - (int32_t)p->pad_h;
        const uint32_t kp0 = ((ic * p->KH + kh) * p->KW_e) >> 1;
        const uint32_t ntile0 = r * nt_per_row;
        if (ih < 0 || (uint32_t)ih >= p->H_in) {
            for (uint32_t j = 0u; j < npairs; ++j) {
                const uint32_t kp = kp0 + j, kt = kp >> 4, kvec = kp & 15u;
                for (uint32_t t = 0u; t < nt_per_row; ++t)
                    ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile0 + t) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = vzero;
            }
        } else {
            const __fp16 *src = p->in + (size_t)nb * p->C_batch * HW_in + (size_t)ic * HW_in + (size_t)ih * p->W_in;
            /* HVX row copy: full 64-lane chunks with unaligned loads/stores, the tail with a load that
             * never touches a 128B block past the data (src may end at a buffer edge). Stores may run
             * up to 63 lanes past W_in inside the line buffer; re-zero that span for the right pad. */
            {
                __fp16 *dst = buf + p->pad_w;
                uint32_t i = 0u;
                for (; i + 64u <= p->W_in; i += 64u) *(HVX_UVector *)(dst + i) = *(const HVX_UVector *)(src + i);
                if (i < p->W_in) *(HVX_UVector *)(dst + i) = x1e_ld_span_f16(src + i, p->W_in - i);
                *(HVX_UVector *)(dst + p->W_in) = vzero;
            }
            for (uint32_t j = 0u; j < npairs; ++j) {
                const uint32_t kp = kp0 + j, kt = kp >> 4, kvec = kp & 15u;
                const uint32_t kw0 = 2u * j;
                const uint32_t has1 = (kw0 + 1u < p->KW) ? 1u : 0u;
                for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                    HVX_Vector v0, v1;
                    if (sw == 1u) {
                        const __fp16 *q = buf + p->ow0 + c + kw0;
                        v0 = *(const HVX_UVector *)q;
                        v1 = has1 ? *(const HVX_UVector *)(q + 1u) : vzero;
                    } else {
                        const __fp16 *q = buf + 2u * (p->ow0 + c) + kw0;
                        const HVX_VectorPair d = Q6_W_vdeal_VVR(*(const HVX_UVector *)(q + 64),
                                                                *(const HVX_UVector *)q, -2);
                        v0 = Q6_V_lo_W(d);
                        v1 = has1 ? Q6_V_hi_W(d) : vzero;
                    }
                    const HVX_VectorPair vp = Q6_W_vshuff_VVR(v1, v0, -2);
                    const uint32_t ntile = ntile0 + (c >> 5);
                    ((HVX_Vector *)(p->tiles_B + ((size_t)ntile * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_lo_W(vp);
                    if (c + 32u < p->Wo_pad)
                        ((HVX_Vector *)(p->tiles_B + ((size_t)(ntile + 1u) * p->n_kt + kt) * X1E_HMX_TILE_ELMS))[kvec] = Q6_V_hi_W(vp);
                }
            }
        }
        if (++kh == p->KH) {
            kh = 0u;
            if (++ic == p->ci_cur) {
                ic = 0u; ++r;
                if (++oh == p->H_out) { oh = 0u; ++nb; }
            }
        }
    }
}

static void x1e_convt_unpack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_convt_unpack_ctx_t *p = (const x1e_convt_unpack_ctx_t *)vctx;
    const uint32_t n_pairs = (p->co_cur + 1u) >> 1;
    const uint32_t chunk = (n_pairs + nt - 1u) / nt;
    const uint32_t ps = tid * chunk;
    uint32_t pe = ps + chunk;
    if (pe > n_pairs) pe = n_pairs;
    const uint32_t HW_out = p->H_out * p->W_out;
    const uint32_t nt_per_row = p->Wo_pad >> 5;

    for (uint32_t rp = ps; rp < pe; ++rp) {
        const uint32_t c0 = rp * 2u, c1 = c0 + 1u;
        const uint32_t has1 = (c1 < p->co_cur) ? 1u : 0u;
        const HVX_Vector *src_tiles = (const HVX_Vector *)(p->tiles_C + (size_t)(rp >> 4) * p->n_nt * X1E_HMX_TILE_ELMS);
        const uint32_t rvec = rp & 15u;
        HVX_Vector vb0 = Q6_V_vzero(), vb1 = Q6_V_vzero();
        if (p->bias) {
            uint16_t u0, u1 = 0u;
            __builtin_memcpy(&u0, &p->bias[p->co0 + c0], 2u);
            vb0 = Q6_V_vsplat_R(((uint32_t)u0 << 16) | u0);
            if (has1) {
                __builtin_memcpy(&u1, &p->bias[p->co0 + c1], 2u);
                vb1 = Q6_V_vsplat_R(((uint32_t)u1 << 16) | u1);
            }
        }
        const uint32_t post = (p->bias || p->act != X1E_NPU_ACT_NONE) ? 1u : 0u;
        /* (nb, oh) of row0 once per channel pair, then advanced without dividing (no HW divider). */
        uint32_t nb = p->row0 / p->H_out, oh = p->row0 - nb * p->H_out;
        for (uint32_t r = 0u; r < p->n_rows; ++r, ++oh) {
            if (oh == p->H_out) { oh = 0u; ++nb; }
            __fp16 *d0 = p->out + ((size_t)nb * p->C_out + p->co0 + c0) * HW_out + (size_t)oh * p->W_out + p->ow0;
            __fp16 *d1 = d0 + HW_out;
            for (uint32_t c = 0u; c < p->w_cur; c += 64u) {
                const uint32_t ntile = r * nt_per_row + (c >> 5);
                const uint32_t n = (p->w_cur - c >= 64u) ? 64u : (p->w_cur - c);
                const HVX_Vector t0 = src_tiles[(size_t)ntile * 16u + rvec];
                const HVX_Vector t1 = (c + 32u < p->Wo_pad) ? src_tiles[(size_t)(ntile + 1u) * 16u + rvec] : Q6_V_vzero();
                const HVX_VectorPair vd = Q6_W_vdeal_VVR(t1, t0, -2);
                HVX_Vector row0 = Q6_V_lo_W(vd), row1 = Q6_V_hi_W(vd);
                if (post) {
                    row0 = hmx_vec_add_bias_act_f16(row0, vb0, p->bias ? 1u : 0u, p->act);
                    if (has1) row1 = hmx_vec_add_bias_act_f16(row1, vb1, p->bias ? 1u : 0u, p->act);
                }
                if (n == 64u) {
                    hvx_storeu_f16_unaligned(d0 + c, row0);
                    if (has1) hvx_storeu_f16_unaligned(d1 + c, row1);
                } else {
                    x1e_vstoreu_bytes(d0 + c, row0, 2u * n);
                    if (has1) x1e_vstoreu_bytes(d1 + c, row1, 2u * n);
                }
            }
        }
    }
}

typedef struct {
    const __fp16 *tiles_C;
    __fp16       *out;
    const __fp16 *bias;
    uint32_t      C_out, W_out, nt_per_row, n_ct_tot, co0, co_cur, r0, n_rows, act;
} x1e_convt_tile_nc_ep_ctx_t;

static __attribute__((noinline)) void x1e_convt_tile_nc_epilogue_worker(uint32_t tid, uint32_t nt_thr, void *vctx) {
    const x1e_convt_tile_nc_ep_ctx_t *p = (const x1e_convt_tile_nc_ep_ctx_t *)vctx;
    const uint32_t n_nt_blk = p->n_rows * p->nt_per_row;
    const uint32_t n_mt = (p->co_cur + 31u) >> 5;
    const uint32_t chunk = (n_nt_blk + nt_thr - 1u) / nt_thr;
    const uint32_t j0 = tid * chunk;
    uint32_t j1 = j0 + chunk;
    if (j1 > n_nt_blk) j1 = n_nt_blk;
    if (j0 >= j1) return;

    const HVX_Vector vzero = Q6_V_vzero();
    const uint32_t rem_w = p->W_out & 31u;
    const uint32_t has_tail_w = (rem_w != 0u) ? 1u : 0u;
    const HVX_VectorPred qw = has_tail_w ? Q6_Q_vsetq_R(4u * rem_w) : Q6_Q_vsetq_R(128u);
    const uint32_t has_bias = p->bias ? 1u : 0u;
    const uint32_t co_ct_base = p->co0 >> 5;

    for (uint32_t j = j0; j < j1; ++j) {
        const uint32_t r = j / p->nt_per_row;
        const uint32_t wt_j = j - r * p->nt_per_row;
        const uint32_t g_nt = (p->r0 + r) * p->nt_per_row + wt_j;
        const uint32_t is_last_wt = (has_tail_w && (wt_j + 1u == p->nt_per_row)) ? 1u : 0u;
        for (uint32_t i = 0u; i < n_mt; ++i) {
            const HVX_Vector *src_t = (const HVX_Vector *)(p->tiles_C + ((size_t)j * n_mt + i) * X1E_HMX_TILE_ELMS);
            HVX_Vector *dst_t = (HVX_Vector *)(p->out + ((size_t)g_nt * p->n_ct_tot + co_ct_base + i) * X1E_HMX_TILE_ELMS);
            const uint32_t c_base = i * 32u;
            if (!has_bias && p->act == X1E_NPU_ACT_NONE && !is_last_wt && (c_base + 32u) <= p->co_cur) {
                for (uint32_t v = 0u; v < 16u; ++v) dst_t[v] = src_t[v];
            } else {
                for (uint32_t v = 0u; v < 16u; ++v) {
                    const uint32_t c0 = c_base + 2u * v, c1 = c0 + 1u;
                    if (c0 >= p->co_cur) { dst_t[v] = vzero; continue; }
                    HVX_Vector x = src_t[v];
                    if (has_bias || p->act != X1E_NPU_ACT_NONE) {
                        HVX_Vector vb = vzero;
                        if (has_bias) {
                            uint16_t u0 = 0u, u1 = 0u;
                            __builtin_memcpy(&u0, &p->bias[p->co0 + c0], 2u);
                            if (c1 < p->co_cur) __builtin_memcpy(&u1, &p->bias[p->co0 + c1], 2u);
                            vb = Q6_V_vsplat_R(((uint32_t)u1 << 16) | u0);
                        }
                        x = hmx_vec_add_bias_act_f16(x, vb, has_bias, p->act);
                    }
                    if (c1 >= p->co_cur) x = Q6_V_vand_VV(x, Q6_V_vsplat_R(0x0000FFFFu));
                    if (is_last_wt) x = Q6_V_vmux_QVV(qw, x, vzero);
                    dst_t[v] = x;
                }
            }
        }
    }
}

typedef struct {
    __fp16  *out;
    uint32_t H_out, nt_per_row, n_ct, rem_w;
} x1e_tile_nc_zero_tail_ctx_t;

static __attribute__((noinline, minsize)) void x1e_tile_nc_zero_rowtail_worker(uint32_t tid, uint32_t nt_thr, void *vctx) {
    const x1e_tile_nc_zero_tail_ctx_t *p = (const x1e_tile_nc_zero_tail_ctx_t *)vctx;
    const uint32_t chunk = (p->H_out + nt_thr - 1u) / nt_thr;
    const uint32_t h0 = tid * chunk;
    uint32_t h1 = h0 + chunk;
    if (h1 > p->H_out) h1 = p->H_out;
    const HVX_VectorPred qw = Q6_Q_vsetq_R(4u * p->rem_w);
    const HVX_Vector vzero = Q6_V_vzero();
    for (uint32_t oh = h0; oh < h1; ++oh) {
        const uint32_t g_nt = (oh + 1u) * p->nt_per_row - 1u;
        for (uint32_t ct = 0u; ct < p->n_ct; ++ct) {
            HVX_Vector *dt = (HVX_Vector *)(p->out + ((size_t)g_nt * p->n_ct + ct) * X1E_HMX_TILE_ELMS);
            for (uint32_t v = 0u; v < 16u; ++v) dt[v] = Q6_V_vmux_QVV(qw, dt[v], vzero);
        }
    }
}

/* ---------- 3x3 stride-1 implicit GEMM (X1E_NPU_CONV_FLAG_IG3) ----------
 * HMX keeps its accumulator across hmx_load_mpy_deep_f16 calls until the store, so an output tile is
 * built from three partial GEMMs, one per kernel row dy: C[co, (r, ow)] = sum_dy A_dy[co, (ic, kw)] x
 * B_row(oh0 + r + dy - 1)[(ic, kw), ow]. Each input row is packed ONCE with K = (ic, kw), kw padded
 * 3 -> 4 (the 4th tap is zero in A), and shared by output rows r-1, r, r+1; the old row pack wrote
 * every input row into the K slots of three output rows. Rows outside [0, H_in) are skipped (their
 * contribution is zero), so no zero rows are packed. A is prepacked on the host as, per C_out block,
 * [dy 0..2][m_tile][k_tile] with K = (local group, ic, kw) block-diagonal over the G batched groups.
 * Only the K summation order changes (dy outermost); every product is the same as before. */
typedef struct {
    const __fp16 *in;          /* (nb, ic0) channel plane */
    __fp16       *tiles_B;     /* [li][t][kt] tiles, li = input row - (oh0*sh - 1) */
    __fp16       *linebuf;
    uint32_t      buf_len, HW_in, H_in, W_in, Wo_pad, ci_cur, n_kt;
    int32_t       ih_base;     /* oh0 * stride_h - 1 */
    uint32_t      n_li;        /* (n_rows - 1) * stride_h + 3 */
    uint32_t      stride_w;    /* 1 or 2 */
} x1e_ig3_pack_ctx_t;

static __attribute__((noinline)) void x1e_ig3_pack_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_ig3_pack_ctx_t *p = (const x1e_ig3_pack_ctx_t *)vctx;
    const HVX_Vector vzero = Q6_V_vzero();
    const uint32_t npr = p->Wo_pad >> 5;
    const uint32_t n_kp = p->n_kt * 16u;
    const uint32_t kp_real = 2u * p->ci_cur;
    /* K-pair padding past 2*ci_cur must be zero (A is zero there, but 0 * garbage may be NaN). */
    if (kp_real < n_kp) {
        for (uint32_t t = tid; t < p->n_li * npr; t += nt) {
            HVX_Vector *tb = (HVX_Vector *)(p->tiles_B + (size_t)t * p->n_kt * X1E_HMX_TILE_ELMS);
            for (uint32_t kp = kp_real; kp < n_kp; ++kp) tb[kp] = vzero;
        }
    }
    const uint32_t c_chunk = (p->ci_cur + nt - 1u) / nt;
    const uint32_t ic0 = tid * c_chunk;
    uint32_t ic1 = ic0 + c_chunk;
    if (ic1 > p->ci_cur) ic1 = p->ci_cur;
    if (ic0 >= ic1) return;
    uint32_t li0 = 0u, li1 = p->n_li;
    if (p->ih_base < 0) li0 = (uint32_t)(-p->ih_base);
    if (p->ih_base + (int32_t)li1 > (int32_t)p->H_in) li1 = (uint32_t)((int32_t)p->H_in - p->ih_base);
    const uint32_t direct_reg = (p->stride_w == 1u && p->W_in <= 62u && p->Wo_pad <= 64u) ? 1u : 0u;
    __fp16 *buf = p->linebuf + (size_t)tid * p->buf_len;
    if (!direct_reg) *(HVX_Vector *)buf = vzero;
    const HVX_VectorPred qw = Q6_Q_vsetq_R(2u * (p->W_in & 63u));
    for (uint32_t ic = ic0; ic < ic1; ++ic) {
        const uint32_t kp0 = 2u * ic, kt = kp0 >> 4, kv = kp0 & 15u; /* kp0 even: kp0, kp0+1 share a tile */
        const __fp16 *in_c = p->in + (size_t)ic * p->HW_in;
        for (uint32_t li = li0; li < li1; ++li) {
            if (p->stride_w == 1u && p->W_in >= 256u && li + 2u < li1) {
                const __fp16 *pf_src = in_c + (size_t)(uint32_t)(p->ih_base + (int32_t)(li + 2u)) * p->W_in;
                x1e_l2fetch_linear(pf_src, (size_t)p->W_in * 2u);
            }
            const __fp16 *src = in_c + (size_t)(uint32_t)(p->ih_base + (int32_t)li) * p->W_in;
            HVX_Vector *tb0 = (HVX_Vector *)(p->tiles_B + ((size_t)li * npr * p->n_kt + kt) * X1E_HMX_TILE_ELMS) + kv;
            const size_t tstep = (size_t)p->n_kt * X1E_HMX_TILE_ELMS / 64u; /* vectors per N tile */
            if (direct_reg) {
                HVX_Vector a1 = x1e_ld_span_f16(src, p->W_in);
                a1 = Q6_V_vmux_QVV(qw, a1, vzero);
                const HVX_Vector a0 = Q6_V_vlalign_VVR(a1, vzero, 2u);
                const HVX_Vector a2 = Q6_V_valign_VVR(vzero, a1, 2u);
                const HVX_VectorPair vp0 = Q6_W_vshuff_VVR(a1, a0, -2);
                const HVX_VectorPair vp1 = Q6_W_vshuff_VVR(vzero, a2, -2);
                tb0[0] = Q6_V_lo_W(vp0);
                tb0[1] = Q6_V_lo_W(vp1);
                if (npr > 1u) {
                    tb0[tstep] = Q6_V_hi_W(vp0);
                    tb0[tstep + 1u] = Q6_V_hi_W(vp1);
                }
                continue;
            }
            {
                __fp16 *dst = buf + 1u;
                uint32_t i = 0u;
                for (; i + 64u <= p->W_in; i += 64u) *(HVX_UVector *)(dst + i) = *(const HVX_UVector *)(src + i);
                if (i < p->W_in) *(HVX_UVector *)(dst + i) = x1e_ld_span_f16(src + i, p->W_in - i);
                *(HVX_UVector *)(dst + p->W_in) = vzero;
                if (p->stride_w == 2u) *(HVX_UVector *)(dst + p->W_in + 64u) = vzero;
            }
            if (p->stride_w == 2u) {
                for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                    const __fp16 *brow = buf + 2u * c;
                    const HVX_Vector v0 = *(const HVX_UVector *)(brow);
                    const HVX_Vector v1 = *(const HVX_UVector *)(brow + 64u);
                    const HVX_Vector v2 = *(const HVX_UVector *)(brow + 2u);
                    const HVX_Vector v3 = *(const HVX_UVector *)(brow + 66u);
                    const HVX_VectorPair d01 = Q6_W_vdeal_VVR(v1, v0, -2);
                    const HVX_VectorPair d23 = Q6_W_vdeal_VVR(v3, v2, -2);
                    const HVX_Vector a0 = Q6_V_lo_W(d01);
                    const HVX_Vector a1 = Q6_V_hi_W(d01);
                    const HVX_Vector a2 = Q6_V_lo_W(d23);
                    const HVX_VectorPair vp0 = Q6_W_vshuff_VVR(a1, a0, -2);
                    const HVX_VectorPair vp1 = Q6_W_vshuff_VVR(vzero, a2, -2);
                    HVX_Vector *tb = tb0 + (size_t)(c >> 5) * tstep;
                    tb[0] = Q6_V_lo_W(vp0);
                    tb[1] = Q6_V_lo_W(vp1);
                    if (c + 32u < p->Wo_pad) {
                        tb[tstep] = Q6_V_hi_W(vp0);
                        tb[tstep + 1u] = Q6_V_hi_W(vp1);
                    }
                }
            } else {
                for (uint32_t c = 0u; c < p->Wo_pad; c += 64u) {
                    const __fp16 *brow = buf + c;
                    const HVX_Vector a0 = *(const HVX_UVector *)(brow);
                    const HVX_Vector a1 = *(const HVX_UVector *)(brow + 1u);
                    const HVX_Vector a2 = *(const HVX_UVector *)(brow + 2u);
                    const HVX_VectorPair vp0 = Q6_W_vshuff_VVR(a1, a0, -2);
                    const HVX_VectorPair vp1 = Q6_W_vshuff_VVR(vzero, a2, -2);
                    HVX_Vector *tb = tb0 + (size_t)(c >> 5) * tstep;
                    tb[0] = Q6_V_lo_W(vp0);
                    tb[1] = Q6_V_lo_W(vp1);
                    if (c + 32u < p->Wo_pad) {
                        tb[tstep] = Q6_V_hi_W(vp0);
                        tb[tstep + 1u] = Q6_V_hi_W(vp1);
                    }
                }
            }
        }
    }
}

static __attribute__((noinline)) void hmx_exec_ig3(const uint8_t *vtcm_A, const uint8_t *vtcm_B, uint8_t *vtcm_C,
                                                   uint8_t *vtcm_scales, uint32_t n_mt, uint32_t n_rows, uint32_t npr,
                                                   uint32_t n_kt, int32_t ih_base, uint32_t H_in, uint32_t stride_h,
                                                   uint32_t relu_hw, uint32_t out_nt_major) {
    int lrc = x1e_hvx_lock_scoped();
    int mlrc = g_x1e_hmx_held ? -1 : x1e_hmx_hw_lock_scoped();
    hmx_init_scales_1_0(vtcm_scales);
    const size_t a_dy = (size_t)n_mt * n_kt * X1E_HMX_TILE_BYTES;
    const size_t b_li = (size_t)npr * n_kt * X1E_HMX_TILE_BYTES;
    const uint32_t n_nt = n_rows * npr;
    for (uint32_t r = 0u; r < n_rows; ++r) {
        /* dy range whose input row oh0*sh + r*sh + dy - 1 = ih_base + r*sh + dy lies inside [0, H_in) */
        uint32_t dy0 = 0u, dy1 = 3u;
        const int32_t ih0 = ih_base + (int32_t)(r * stride_h);
        if (ih0 < 0) dy0 = (uint32_t)(-ih0);
        if (ih0 + 3 > (int32_t)H_in) dy1 = (uint32_t)((int32_t)H_in - ih0);
        for (uint32_t t = 0u; t < npr; ++t) {
            const uint32_t j = r * npr + t;
            for (uint32_t i = 0u; i < n_mt; ++i) {
                uint8_t *out_tile = vtcm_C + (out_nt_major ? ((size_t)j * n_mt + i) : ((size_t)i * n_nt + j)) * X1E_HMX_TILE_BYTES;
                hmx_clracc_f16();
                for (uint32_t dy = dy0; dy < dy1; ++dy) {
                    const uint8_t *act_row = vtcm_A + dy * a_dy + (size_t)i * n_kt * X1E_HMX_TILE_BYTES;
                    const uint8_t *wt_col = vtcm_B + (size_t)(r * stride_h + dy) * b_li + (size_t)t * n_kt * X1E_HMX_TILE_BYTES;
                    hmx_mac_tiles_f16(act_row, wt_col, n_kt);
                }
                hmx_set_bias_vtcm(vtcm_scales);
                if (relu_hw) hmx_store_after_pos_f16(out_tile, 0u);
                else         hmx_store_after_f16(out_tile, 0u);
            }
        }
    }
    if (!g_x1e_hmx_held) x1e_hmx_hw_unlock_scoped(mlrc);
    x1e_hvx_unlock_scoped(lrc);
}

/* Returns -103 if the shape is not a 3x3 / stride 1-2 / pad 1 / dilation 1 conv with W_out <= 512, -102 if
 * VTCM cannot hold one output row. Weights: host IG3 layout (see above), KW_e = 4. */
static __attribute__((noinline)) int x1e_hmx_conv3x3_ig3(uint8_t *vtcm_base, uint32_t scratch_cap, x1e_pool_run_fn_t pool_run_fn,
                                                        uint32_t N_batch, uint32_t C_in, uint32_t H_in, uint32_t W_in,
                                                        uint32_t C_out, uint32_t H_out, uint32_t W_out,
                                                        uint32_t stride_h, uint32_t stride_w, uint32_t act,
                                                        uint32_t groups, uint32_t out_tile_nc,
                                                        const __fp16 *in, const __fp16 *wt, const __fp16 *bias, __fp16 *out) {
    if (groups == 0u || (C_in % groups) || (C_out % groups)) return -103;
    if (!((stride_h == 1u && stride_w == 1u) || (stride_h == 2u && stride_w == 2u))) return -103;
    if (H_out != (H_in + 2u - 3u) / stride_h + 1u || W_out != (W_in + 2u - 3u) / stride_w + 1u ||
        W_out == 0u || W_out > 512u || H_out == 0u) return -103;
    if (out_tile_nc && N_batch != 1u) return -103;
    const uint32_t ci_g = C_in / groups, co_g = C_out / groups;
    if (groups > 1u && (co_g > 128u || ci_g < 4u)) return -103;
    const uint32_t Wo_pad = (W_out + 31u) & ~31u;
    const uint32_t npr = Wo_pad >> 5;
    const uint32_t buf_len = (Wo_pad * stride_w + 256u) & ~63u;
    uint32_t G = 1u;
    if (groups > 1u) { G = 128u / co_g; if (G > groups) G = groups; if (G == 0u) G = 1u; }
    const uint32_t Co_blk = (groups > 1u) ? G * co_g : ((C_out > 512u) ? 512u : C_out);
    const uint32_t K_blk = ((groups > 1u) ? G * ci_g : C_in) * 4u;
    const uint32_t n_kt_max = (K_blk + 31u) >> 5;
    const size_t K_pad = (size_t)n_kt_max * 32u;
    const size_t M_pad = ((size_t)Co_blk + 31u) & ~(size_t)31u;
    uint32_t R = X1E_HMX_N_CAP / Wo_pad;
    if (R > H_out) R = H_out;
    for (;;) {
        const uint32_t n_in_rows_max = (R - 1u) * stride_h + 3u;
        const size_t need = (3u * M_pad * K_pad + (size_t)n_in_rows_max * Wo_pad * K_pad + M_pad * R * Wo_pad) * 2u +
                            4u * (size_t)buf_len * 2u + 8192u;
        if (need <= scratch_cap) break;
        if (R > 1u) R = (R + 1u) >> 1;
        else return -102;
    }
    if (out_tile_nc && Co_blk < C_out && (Co_blk & 31u) != 0u) return -103;
    const uint32_t n_ct_tot = (C_out + 31u) >> 5;
    uint8_t *vtcm_scales = vtcm_base;
    uint8_t *vtcm_A = vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF;
    uint8_t *vtcm_B = vtcm_A + 3u * M_pad * K_pad * 2u;
    uint8_t *vtcm_C = vtcm_B + (size_t)((R - 1u) * stride_h + 3u) * Wo_pad * K_pad * 2u;
    __fp16 *linebuf = (__fp16 *)(((uintptr_t)(vtcm_C + M_pad * R * Wo_pad * 2u) + 127u) & ~(uintptr_t)127u);
    const uint32_t hw_relu = (!bias && act == X1E_NPU_ACT_RELU) ? 1u : 0u;
    const uint32_t HW_in = H_in * W_in;

    const __fp16 *wt_a_cur = wt;
    for (uint32_t co0 = 0u; co0 < C_out; co0 += Co_blk) {
        const uint32_t co_cur = (C_out - co0 < Co_blk) ? (C_out - co0) : Co_blk;
        const uint32_t n_mt = (co_cur + 31u) >> 5;
        uint32_t ic0 = 0u, ci_cur = C_in;
        if (groups > 1u) { ic0 = (co0 / co_g) * ci_g; ci_cur = (co_cur / co_g) * ci_g; }
        const uint32_t n_kt = (ci_cur * 4u + 31u) >> 5;
        X1E_PH_BEGIN();
        {
            const size_t a_bytes = 3u * (size_t)n_mt * n_kt * X1E_HMX_TILE_BYTES;
            hmx_copy_4t_ctx_t actx_cp = { vtcm_A, (const uint8_t *)wt_a_cur, a_bytes };
            pool_run_fn((a_bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &actx_cp);
            wt_a_cur += 3u * (size_t)n_mt * n_kt * X1E_HMX_TILE_ELMS;
        }
        X1E_PH_MARK(5);
        for (uint32_t nb = 0u; nb < N_batch; ++nb) {
            for (uint32_t oh0 = 0u; oh0 < H_out; oh0 += R) {
                const uint32_t n_rows = (H_out - oh0 < R) ? (H_out - oh0) : R;
                const uint32_t r0 = nb * H_out + oh0;
                const uint32_t n_nt = n_rows * npr;
                const int32_t ih_base = (int32_t)(oh0 * stride_h) - 1;
                const uint32_t n_li = (n_rows - 1u) * stride_h + 3u;
                x1e_ig3_pack_ctx_t pctx = {
                    in + ((size_t)nb * C_in + ic0) * HW_in, (__fp16 *)vtcm_B, linebuf, buf_len,
                    HW_in, H_in, W_in, Wo_pad, ci_cur, n_kt, ih_base, n_li, stride_w
                };
                pool_run_fn(4u, x1e_ig3_pack_worker, &pctx);
                X1E_PH_MARK(4);
                hmx_exec_ig3(vtcm_A, vtcm_B, vtcm_C, vtcm_scales, n_mt, n_rows, npr, n_kt, ih_base, H_in, stride_h,
                             hw_relu, out_tile_nc);
                X1E_PH_MARK(2);
                const uint32_t post_act = hw_relu ? X1E_NPU_ACT_NONE : act;
                if (out_tile_nc) {
                    if (!bias && post_act == X1E_NPU_ACT_NONE && Co_blk >= C_out && (C_out & 31u) == 0u && (W_out & 31u) == 0u) {
                        const size_t cp_bytes = (size_t)n_nt * n_mt * X1E_HMX_TILE_BYTES;
                        hmx_copy_4t_ctx_t cctx = { (uint8_t *)(out + (size_t)r0 * npr * n_ct_tot * X1E_HMX_TILE_ELMS), vtcm_C, cp_bytes };
                        pool_run_fn((cp_bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &cctx);
                    } else {
                        x1e_convt_tile_nc_ep_ctx_t ep = {
                            (const __fp16 *)vtcm_C, out, bias, C_out, W_out, npr, n_ct_tot,
                            co0, co_cur, r0, n_rows, post_act
                        };
                        pool_run_fn((n_nt >= 4u) ? 4u : 1u, x1e_convt_tile_nc_epilogue_worker, &ep);
                    }
                } else {
                    x1e_convt_unpack_ctx_t uctx = {
                        (const __fp16 *)vtcm_C, out, bias, C_out, H_out, W_out, Wo_pad, 0u, W_out, co0, co_cur, r0, n_rows, n_nt,
                        post_act
                    };
                    pool_run_fn((co_cur >= 8u) ? 4u : 1u, x1e_convt_unpack_worker, &uctx);
                }
                X1E_PH_MARK(3);
            }
        }
    }
    return 0;
}

/* Returns -100 if the shape does not fit this path (caller falls back). Weights raw [C_out, C_in/groups*KH*KW].
 * groups > 1: G consecutive groups are batched into one HMX pass with a block-diagonal A
 * ([G*co_g, G*ci_g*KH*KW]) built in VTCM; B is the im2col of just those G*ci_g input channels. */
static __attribute__((noinline, minsize)) int x1e_hmx_conv2d_nchw_t(uint8_t *vtcm_base, uint32_t scratch_cap, x1e_pool_run_fn_t pool_run_fn,
                                        uint32_t N_batch, uint32_t C_in, uint32_t H_in, uint32_t W_in,
                                        uint32_t C_out, uint32_t KH, uint32_t KW,
                                        uint32_t stride_h, uint32_t stride_w,
                                        uint32_t pad_h, uint32_t pad_w, uint32_t dil_h, uint32_t dil_w,
                                        uint32_t H_out, uint32_t W_out, uint32_t act, uint32_t groups,
                                        uint32_t wt_kw_padded, uint32_t a_prepacked, uint32_t out_tile_nc,
                                        const __fp16 *in, const __fp16 *wt, const __fp16 *bias, __fp16 *out) {
    if (a_prepacked == 2u) {
        if (KH != 3u || KW != 3u || stride_h != stride_w || !(stride_h == 1u || stride_h == 2u) ||
            pad_h != 1u || pad_w != 1u || dil_h != 1u || dil_w != 1u || wt_kw_padded) return -103;
        return x1e_hmx_conv3x3_ig3(vtcm_base, scratch_cap, pool_run_fn, N_batch, C_in, H_in, W_in, C_out,
                                   H_out, W_out, stride_h, stride_w, act, groups, out_tile_nc, in, wt, bias, out);
    }
    if (groups == 0u || (C_in % groups) || (C_out % groups)) return -100;
    const uint32_t ci_g = C_in / groups, co_g = C_out / groups;
    const uint32_t Kg = ci_g * KH * KW;               /* weight row length */
    const uint32_t W_tile = (W_out > 512u) ? 512u : W_out;
    const uint32_t Wo_pad = (W_tile + 31u) & ~31u;
    const uint32_t rows_tot = N_batch * H_out;
    if (Wo_pad > 512u || Wo_pad == 0u || rows_tot == 0u || Kg == 0u) return -100;
    if (groups > 1u && (co_g > 128u || ci_g < 4u)) return -100;
    /* Row-buffered pack for stride 1/2, dilation 1 (see x1e_convt_rowpack_worker). */
    const uint32_t rowpack = ((stride_w == 1u || stride_w == 2u) && dil_w == 1u && dil_h == 1u && KW >= 2u) ? 1u : 0u;
    const uint32_t KW_e = rowpack ? (KW + (KW & 1u)) : KW;
    const uint32_t Kg_e = ci_g * KH * KW_e;          /* packed K per group (zero taps included) */
    const uint32_t buf_len = rowpack ? ((W_out * stride_w + KW_e + 128u + pad_w + W_in + 63u) & ~63u) : 0u;
    /* Host-padded weights (X1E_NPU_CONV_FLAG_KW_PADDED) are already [Co, ci_g*KH*KW_e]. */
    if (wt_kw_padded && (!rowpack || KW_e == KW)) return -101;
    const uint32_t Kg_w = wt_kw_padded ? Kg_e : Kg;  /* weight row length in memory */
    const uint32_t restage = (!a_prepacked && (groups > 1u || (KW_e != KW && !wt_kw_padded))) ? 1u : 0u;

    if (out_tile_nc && (N_batch != 1u || W_out > 512u)) return -100;
    const uint32_t n_ct_tot = (C_out + 31u) >> 5;
    const uint32_t nt_per_row = Wo_pad >> 5;
    /* G groups per pass (groups == 1: one "group" = all channels, Co blocked up to 512) */
    uint32_t G = 1u;
    if (groups > 1u) { G = 128u / co_g; if (G > groups) G = groups; if (G == 0u) G = 1u; }
    uint32_t R = X1E_HMX_N_CAP / Wo_pad;   /* output rows per pass (N = R * Wo_pad columns) */
    if (N_batch > 1u && R > H_out) R = H_out;
    if (R > rows_tot) R = rows_tot;
    uint32_t Co_blk = (groups > 1u) ? G * co_g : ((C_out > 512u) ? 512u : C_out);
    for (;;) {
        const uint32_t K_blk = (groups > 1u) ? G * Kg_e : Kg_e;
        const size_t K_pad = ((size_t)K_blk + 31u) & ~(size_t)31u;
        const size_t M_pad = ((size_t)Co_blk + 31u) & ~(size_t)31u;
        const size_t stage = restage ? M_pad * K_pad * 2u : 0u;
        const size_t need = (M_pad * K_pad + (size_t)R * Wo_pad * K_pad + M_pad * R * Wo_pad) * 2u + stage + K_pad * 8u +
                            4u * (size_t)buf_len * 2u + 8192u;
        if (need <= scratch_cap) break;
        if (R > 1u) R = (R + 1u) >> 1;
        else if (a_prepacked) return -102;
        else if (groups > 1u && G > 1u) { G >>= 1; Co_blk = G * co_g; }
        else if (groups == 1u && Co_blk > 32u) Co_blk = ((Co_blk >> 1) + 31u) & ~31u;
        else return -100;
    }
    if (out_tile_nc && Co_blk < C_out && (Co_blk & 31u) != 0u) return -100;
    const uint32_t K_blk_max = (groups > 1u) ? G * Kg_e : Kg_e;
    const uint32_t n_kt_max = (K_blk_max + 31u) >> 5;
    const size_t M_pad_max = ((size_t)Co_blk + 31u) & ~(size_t)31u;

    uint8_t *vtcm_scales = vtcm_base;
    uint8_t *vtcm_A = vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF;
    uint8_t *vtcm_B = vtcm_A + M_pad_max * n_kt_max * 64u;
    uint8_t *vtcm_C = vtcm_B + (size_t)R * Wo_pad * n_kt_max * 64u;
    __fp16  *stage  = (__fp16 *)(vtcm_C + M_pad_max * R * Wo_pad * 2u);
    uint32_t *ktab  = (uint32_t *)((uint8_t *)stage + (restage ? M_pad_max * n_kt_max * 64u : 0u));
    __fp16  *linebuf = (__fp16 *)(((uintptr_t)ktab + (size_t)n_kt_max * 32u * 8u + 127u) & ~(uintptr_t)127u);
    const uint32_t hw_relu = (!bias && act == X1E_NPU_ACT_RELU) ? 1u : 0u;

    const __fp16 *wt_a_cur = wt;
    for (uint32_t co0 = 0u; co0 < C_out; co0 += Co_blk) {
        const uint32_t co_cur = (C_out - co0 < Co_blk) ? (C_out - co0) : Co_blk;
        const uint32_t n_mt = (co_cur + 31u) >> 5;
        uint32_t ic0 = 0u, ci_cur = C_in, K_cur = Kg_e;
        X1E_PH_BEGIN();
        if (groups > 1u) {
            const uint32_t g0 = co0 / co_g, g_cur = co_cur / co_g;
            ic0 = g0 * ci_g; ci_cur = g_cur * ci_g; K_cur = g_cur * Kg_e;
        }
        const uint32_t n_kt = (K_cur + 31u) >> 5;
        if (co0 == 0u && !rowpack) x1e_convt_build_ktab(ktab, ci_cur, H_in * W_in, KH, KW, dil_h, dil_w, pad_h, pad_w);
        if (a_prepacked) {
            const size_t a_bytes = (size_t)n_mt * n_kt * X1E_HMX_TILE_BYTES;
            hmx_copy_4t_ctx_t actx_cp = { vtcm_A, (const uint8_t *)wt_a_cur, a_bytes };
            pool_run_fn((a_bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &actx_cp);
            wt_a_cur += (size_t)n_mt * n_kt * X1E_HMX_TILE_ELMS;
        } else {
            if (restage) {
                /* dense rows [co_cur, K_cur]: block-diagonal over groups, KW padded to KW_e */
                const HVX_Vector vzero_st = Q6_V_vzero();
                const size_t st_bytes = (size_t)co_cur * K_cur * 2u;
                size_t zb = 0u;
                for (; zb + 128u <= st_bytes; zb += 128u) *(HVX_Vector *)((uint8_t *)stage + zb) = vzero_st;
                if (zb < st_bytes) __builtin_memset((uint8_t *)stage + zb, 0, st_bytes - zb);
                uint32_t gl = 0u, in_g = 0u;   /* local group of row r, without dividing */
                for (uint32_t r = 0u; r < co_cur; ++r) {
                    const __fp16 *wr = wt + (size_t)(co0 + r) * Kg_w;
                    __fp16 *sr = stage + (size_t)r * K_cur + (size_t)gl * Kg_e;
                    if (KW_e == KW || wt_kw_padded) {
                        __builtin_memcpy(sr, wr, (size_t)Kg_e * 2u);
                    } else {
                        for (uint32_t t = 0u; t < ci_g * KH; ++t)
                            __builtin_memcpy(sr + (size_t)t * KW_e, wr + (size_t)t * KW, (size_t)KW * 2u);
                    }
                    if (groups > 1u && ++in_g == co_g) { in_g = 0u; ++gl; }
                }
            }
            hmx_pack_rm_ctx_t actx = restage
                ? (hmx_pack_rm_ctx_t){ stage, (__fp16 *)vtcm_A, co_cur, K_cur, K_cur, 0u, co_cur, n_kt }
                : (hmx_pack_rm_ctx_t){ wt, (__fp16 *)vtcm_A, C_out, K_cur, Kg_w, co0, co_cur, n_kt };
            pool_run_fn((co_cur >= 8u) ? 4u : 1u, hmx_pack_rm_worker, &actx);
        }
        X1E_PH_MARK(5);
        for (uint32_t r0 = 0u; r0 < rows_tot; r0 += R) {
            const uint32_t n_rows = (rows_tot - r0 < R) ? (rows_tot - r0) : R;
            for (uint32_t ow0 = 0u; ow0 < W_out; ow0 += W_tile) {
                const uint32_t w_cur = (W_out - ow0 < W_tile) ? (W_out - ow0) : W_tile;
                const uint32_t wt_pad = (w_cur + 31u) & ~31u;
                const uint32_t n_nt = (n_rows * wt_pad) >> 5;
                if (rowpack) {
                    x1e_convt_rowpack_ctx_t rctx = {
                        in + (size_t)ic0 * H_in * W_in, (__fp16 *)vtcm_B, linebuf, buf_len,
                        C_in, H_in, W_in, KH, KW, KW_e, stride_h, stride_w, pad_h, pad_w,
                        H_out, wt_pad, ow0, r0, n_rows, ci_cur, n_kt
                    };
                    pool_run_fn(4u, x1e_convt_rowpack_worker, &rctx);
                } else {
                    x1e_convt_bpack_ctx_t bctx = {
                        in + (size_t)ic0 * H_in * W_in, (__fp16 *)vtcm_B, ci_cur, H_in, W_in, KH, KW, stride_h, stride_w,
                        pad_h, pad_w, dil_h, dil_w, H_out, W_out, wt_pad, ow0, w_cur, r0, n_rows, K_cur, n_kt, C_in, ktab
                    };
                    if (KH == 1u && KW == 1u && stride_w == 2u && pad_h == 0u && pad_w == 0u && dil_h == 1u && dil_w == 1u) {
                        pool_run_fn(4u, x1e_convt_1x1_s2_bpack_worker, &bctx);
                    } else {
                        pool_run_fn(4u, x1e_convt_bpack_worker, &bctx);
                    }
                }
                X1E_PH_MARK(4);
                hmx_exec_tiles_gemm_f16_layout(vtcm_A, vtcm_B, vtcm_C, vtcm_scales, n_mt, n_nt, n_kt, hw_relu, out_tile_nc);
                X1E_PH_MARK(2);
                if (out_tile_nc) {
                    const uint32_t post_act = hw_relu ? X1E_NPU_ACT_NONE : act;
                    if (!bias && post_act == X1E_NPU_ACT_NONE && Co_blk >= C_out && (C_out & 31u) == 0u && (W_out & 31u) == 0u) {
                        const size_t cp_bytes = (size_t)n_nt * n_mt * X1E_HMX_TILE_BYTES;
                        hmx_copy_4t_ctx_t cctx = { (uint8_t *)(out + (size_t)r0 * nt_per_row * n_ct_tot * X1E_HMX_TILE_ELMS), vtcm_C, cp_bytes };
                        pool_run_fn((cp_bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &cctx);
                    } else {
                        x1e_convt_tile_nc_ep_ctx_t ep = {
                            (const __fp16 *)vtcm_C, out, bias, C_out, W_out, nt_per_row, n_ct_tot,
                            co0, co_cur, r0, n_rows, post_act
                        };
                        pool_run_fn((n_nt >= 4u) ? 4u : 1u, x1e_convt_tile_nc_epilogue_worker, &ep);
                    }
                } else {
                    x1e_convt_unpack_ctx_t uctx = {
                        (const __fp16 *)vtcm_C, out, bias, C_out, H_out, W_out, wt_pad, ow0, w_cur, co0, co_cur, r0, n_rows, n_nt,
                        hw_relu ? X1E_NPU_ACT_NONE : act
                    };
                    pool_run_fn((co_cur >= 8u) ? 4u : 1u, x1e_convt_unpack_worker, &uctx);
                }
                X1E_PH_MARK(3);
            }
        }
    }
    return 0;
}

typedef struct {
    uint32_t N_batch, C_in, C_out, HW, act;
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16 *out;
} x1e_conv1x1_small_ctx_t;

static __attribute__((noinline)) void x1e_conv1x1_nchw_small_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_conv1x1_small_ctx_t *p = (const x1e_conv1x1_small_ctx_t *)vctx;
    const uint32_t HW = p->HW;
    const uint32_t C_in = p->C_in;
    const uint32_t C_out = p->C_out;
    const size_t in_n_stride = (size_t)C_in * HW;
    const size_t out_n_stride = (size_t)C_out * HW;
    const HVX_Vector vzero = Q6_V_vzero();
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);

    /* Fast path A: HW == 1 (1x1x1 SE layers) - vector dot product along C_in */
    if (HW == 1u) {
        const uint32_t total_co = p->N_batch * C_out;
        const uint32_t chunk = (total_co + nt - 1u) / nt;
        const uint32_t w0 = tid * chunk;
        const uint32_t w1 = (w0 + chunk < total_co) ? (w0 + chunk) : total_co;
        for (uint32_t wi = w0; wi < w1; ++wi) {
            const uint32_t nb = wi / C_out;
            const uint32_t co = wi % C_out;
            const __fp16 *in_n = p->in + (size_t)nb * in_n_stride;
            const __fp16 *w = p->wt + (size_t)co * C_in;
            HVX_Vector alo = vzero, ahi = vzero;
            for (uint32_t ci = 0u; ci < C_in; ci += 64u) {
                const uint32_t n = (C_in - ci < 64u) ? (C_in - ci) : 64u;
                HVX_Vector vx = (n == 64u) ? (*(const HVX_UVector *)(in_n + ci)) : x1e_ld_span_f16(in_n + ci, n);
                HVX_Vector vw = (n == 64u) ? (*(const HVX_UVector *)(w + ci)) : x1e_ld_span_f16(w + ci, n);
                if (n < 64u) {
                    const HVX_VectorPred q = Q6_Q_vsetq_R(2u * n);
                    vx = Q6_V_vmux_QVV(q, vx, vzero);
                    vw = Q6_V_vmux_QVV(q, vw, vzero);
                }
                HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vx, vw);
                alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(pr));
                ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(pr));
            }
            float tmp[32] __attribute__((aligned(128)));
            *(HVX_Vector *)tmp = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(alo, ahi));
            float sum = p->bias ? (float)p->bias[co] : 0.0f;
            for (uint32_t j = 0u; j < 32u; ++j) sum += tmp[j];
            if (p->act != X1E_NPU_ACT_NONE) sum = x1e_apply_act(sum, p->act);
            p->out[(size_t)nb * out_n_stride + co] = (__fp16)sum;
        }
        return;
    }

    /* Fast path B: HW > 1 with 4x C_out register blocking */
    const uint32_t n_blk = (HW + 63u) >> 6;
    const uint32_t n_co4 = (C_out + 3u) >> 2;
    const uint32_t total_g4 = p->N_batch * n_co4;
    const uint32_t split_co = (total_g4 >= 4u) ? 1u : 0u;
    const uint32_t n_work = split_co ? total_g4 : n_blk;
    const uint32_t chunk = (n_work + nt - 1u) / nt;
    const uint32_t w0 = tid * chunk;
    const uint32_t w1 = (w0 + chunk < n_work) ? (w0 + chunk) : n_work;
    if (w0 >= w1) return;

    for (uint32_t wi = w0; wi < w1; ++wi) {
        const uint32_t nb0 = split_co ? (wi / n_co4) : 0u;
        const uint32_t nb1 = split_co ? (nb0 + 1u) : p->N_batch;
        const uint32_t g0  = split_co ? (wi % n_co4) : 0u;
        const uint32_t g1  = split_co ? (g0 + 1u) : n_co4;
        const uint32_t b0  = split_co ? 0u : wi;
        const uint32_t b1  = split_co ? n_blk : (wi + 1u);
        for (uint32_t nb = nb0; nb < nb1; ++nb) {
            const __fp16 *in_n = p->in + (size_t)nb * in_n_stride;
            __fp16 *out_n = p->out + (size_t)nb * out_n_stride;
            for (uint32_t g = g0; g < g1; ++g) {
                const uint32_t co_base = g << 2;
                const uint32_t co_cnt = (C_out - co_base < 4u) ? (C_out - co_base) : 4u;
                if (co_cnt == 4u) {
                    const __fp16 *w0p = p->wt + (size_t)(co_base + 0u) * C_in;
                    const __fp16 *w1p = p->wt + (size_t)(co_base + 1u) * C_in;
                    const __fp16 *w2p = p->wt + (size_t)(co_base + 2u) * C_in;
                    const __fp16 *w3p = p->wt + (size_t)(co_base + 3u) * C_in;
                    HVX_Vector bl0 = vzero, bh0 = vzero, bl1 = vzero, bh1 = vzero;
                    HVX_Vector bl2 = vzero, bh2 = vzero, bl3 = vzero, bh3 = vzero;
                    if (p->bias) {
                        uint16_t bu0, bu1, bu2, bu3;
                        __builtin_memcpy(&bu0, &p->bias[co_base + 0u], 2u);
                        __builtin_memcpy(&bu1, &p->bias[co_base + 1u], 2u);
                        __builtin_memcpy(&bu2, &p->bias[co_base + 2u], 2u);
                        __builtin_memcpy(&bu3, &p->bias[co_base + 3u], 2u);
                        HVX_VectorPair bp0 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu0 << 16) | bu0), v1);
                        HVX_VectorPair bp1 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu1 << 16) | bu1), v1);
                        HVX_VectorPair bp2 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu2 << 16) | bu2), v1);
                        HVX_VectorPair bp3 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu3 << 16) | bu3), v1);
                        bl0 = Q6_V_lo_W(bp0); bh0 = Q6_V_hi_W(bp0);
                        bl1 = Q6_V_lo_W(bp1); bh1 = Q6_V_hi_W(bp1);
                        bl2 = Q6_V_lo_W(bp2); bh2 = Q6_V_hi_W(bp2);
                        bl3 = Q6_V_lo_W(bp3); bh3 = Q6_V_hi_W(bp3);
                    }
                    __fp16 *o0 = out_n + (size_t)(co_base + 0u) * HW;
                    __fp16 *o1 = out_n + (size_t)(co_base + 1u) * HW;
                    __fp16 *o2 = out_n + (size_t)(co_base + 2u) * HW;
                    __fp16 *o3 = out_n + (size_t)(co_base + 3u) * HW;
                    for (uint32_t b = b0; b < b1; ++b) {
                        const uint32_t pos = b * 64u;
                        const uint32_t n = (HW - pos < 64u) ? (HW - pos) : 64u;
                        HVX_Vector a0l = bl0, a0h = bh0, a1l = bl1, a1h = bh1;
                        HVX_Vector a2l = bl2, a2h = bh2, a3l = bl3, a3h = bh3;
                        if (n == 64u) {
                            const __fp16 *ip = in_n + pos;
                            for (uint32_t ci = 0u; ci < C_in; ++ci, ip += HW) {
                                if (HW >= 512u && ci + 2u < C_in) {
                                    x1e_l2fetch_linear(ip + 2u * (size_t)HW, 128u);
                                }
                                const HVX_Vector vx = (*(const HVX_UVector *)(ip));
                                uint16_t wu0, wu1, wu2, wu3;
                                __builtin_memcpy(&wu0, &w0p[ci], 2u);
                                __builtin_memcpy(&wu1, &w1p[ci], 2u);
                                __builtin_memcpy(&wu2, &w2p[ci], 2u);
                                __builtin_memcpy(&wu3, &w3p[ci], 2u);
                                HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0));
                                HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1));
                                HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu2 << 16) | wu2));
                                HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu3 << 16) | wu3));
                                a0l = Q6_Vqf32_vadd_Vqf32Vqf32(a0l, Q6_V_lo_W(p0)); a0h = Q6_Vqf32_vadd_Vqf32Vqf32(a0h, Q6_V_hi_W(p0));
                                a1l = Q6_Vqf32_vadd_Vqf32Vqf32(a1l, Q6_V_lo_W(p1)); a1h = Q6_Vqf32_vadd_Vqf32Vqf32(a1h, Q6_V_hi_W(p1));
                                a2l = Q6_Vqf32_vadd_Vqf32Vqf32(a2l, Q6_V_lo_W(p2)); a2h = Q6_Vqf32_vadd_Vqf32Vqf32(a2h, Q6_V_hi_W(p2));
                                a3l = Q6_Vqf32_vadd_Vqf32Vqf32(a3l, Q6_V_lo_W(p3)); a3h = Q6_Vqf32_vadd_Vqf32Vqf32(a3h, Q6_V_hi_W(p3));
                            }
                            HVX_Vector r0 = qf32_even_odd_to_f16(a0l, a0h);
                            HVX_Vector r1 = qf32_even_odd_to_f16(a1l, a1h);
                            HVX_Vector r2 = qf32_even_odd_to_f16(a2l, a2h);
                            HVX_Vector r3 = qf32_even_odd_to_f16(a3l, a3h);
                            if (p->act != X1E_NPU_ACT_NONE) {
                                r0 = hmx_vec_add_bias_act_f16(r0, vzero, 0u, p->act);
                                r1 = hmx_vec_add_bias_act_f16(r1, vzero, 0u, p->act);
                                r2 = hmx_vec_add_bias_act_f16(r2, vzero, 0u, p->act);
                                r3 = hmx_vec_add_bias_act_f16(r3, vzero, 0u, p->act);
                            }
                            hvx_storeu_f16_unaligned(o0 + pos, r0);
                            hvx_storeu_f16_unaligned(o1 + pos, r1);
                            hvx_storeu_f16_unaligned(o2 + pos, r2);
                            hvx_storeu_f16_unaligned(o3 + pos, r3);
                        } else {
                            const uint32_t mask_bytes = 2u * n;
                            const HVX_VectorPred q = Q6_Q_vsetq_R(mask_bytes);
                            const __fp16 *ip = in_n + pos;
                            for (uint32_t ci = 0u; ci < C_in; ++ci, ip += HW) {
                                const HVX_Vector vx = Q6_V_vmux_QVV(q, x1e_ld_span_f16(ip, n), vzero);
                                uint16_t wu0, wu1, wu2, wu3;
                                __builtin_memcpy(&wu0, &w0p[ci], 2u);
                                __builtin_memcpy(&wu1, &w1p[ci], 2u);
                                __builtin_memcpy(&wu2, &w2p[ci], 2u);
                                __builtin_memcpy(&wu3, &w3p[ci], 2u);
                                HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0));
                                HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1));
                                HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu2 << 16) | wu2));
                                HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu3 << 16) | wu3));
                                a0l = Q6_Vqf32_vadd_Vqf32Vqf32(a0l, Q6_V_lo_W(p0)); a0h = Q6_Vqf32_vadd_Vqf32Vqf32(a0h, Q6_V_hi_W(p0));
                                a1l = Q6_Vqf32_vadd_Vqf32Vqf32(a1l, Q6_V_lo_W(p1)); a1h = Q6_Vqf32_vadd_Vqf32Vqf32(a1h, Q6_V_hi_W(p1));
                                a2l = Q6_Vqf32_vadd_Vqf32Vqf32(a2l, Q6_V_lo_W(p2)); a2h = Q6_Vqf32_vadd_Vqf32Vqf32(a2h, Q6_V_hi_W(p2));
                                a3l = Q6_Vqf32_vadd_Vqf32Vqf32(a3l, Q6_V_lo_W(p3)); a3h = Q6_Vqf32_vadd_Vqf32Vqf32(a3h, Q6_V_hi_W(p3));
                            }
                            HVX_Vector r0 = qf32_even_odd_to_f16(a0l, a0h);
                            HVX_Vector r1 = qf32_even_odd_to_f16(a1l, a1h);
                            HVX_Vector r2 = qf32_even_odd_to_f16(a2l, a2h);
                            HVX_Vector r3 = qf32_even_odd_to_f16(a3l, a3h);
                            if (p->act != X1E_NPU_ACT_NONE) {
                                r0 = hmx_vec_add_bias_act_f16_n(r0, vzero, 0u, p->act, n);
                                r1 = hmx_vec_add_bias_act_f16_n(r1, vzero, 0u, p->act, n);
                                r2 = hmx_vec_add_bias_act_f16_n(r2, vzero, 0u, p->act, n);
                                r3 = hmx_vec_add_bias_act_f16_n(r3, vzero, 0u, p->act, n);
                            }
                            x1e_vstoreu_bytes(o0 + pos, r0, mask_bytes);
                            x1e_vstoreu_bytes(o1 + pos, r1, mask_bytes);
                            x1e_vstoreu_bytes(o2 + pos, r2, mask_bytes);
                            x1e_vstoreu_bytes(o3 + pos, r3, mask_bytes);
                        }
                    }
                } else {
                    for (uint32_t co = co_base; co < co_base + co_cnt; ++co) {
                        const __fp16 *w = p->wt + (size_t)co * C_in;
                        HVX_Vector bl = vzero, bh = vzero;
                        if (p->bias) {
                            uint16_t bu;
                            __builtin_memcpy(&bu, &p->bias[co], 2u);
                            HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu << 16) | bu), v1);
                            bl = Q6_V_lo_W(bp); bh = Q6_V_hi_W(bp);
                        }
                        __fp16 *optr = out_n + (size_t)co * HW;
                        for (uint32_t b = b0; b < b1; ++b) {
                            const uint32_t pos = b * 64u;
                            const uint32_t n = (HW - pos < 64u) ? (HW - pos) : 64u;
                            const uint32_t mask_bytes = 2u * n;
                            const HVX_VectorPred q = Q6_Q_vsetq_R(mask_bytes);
                            HVX_Vector alo = bl, ahi = bh;
                            const __fp16 *ip = in_n + pos;
                            for (uint32_t ci = 0u; ci < C_in; ++ci, ip += HW) {
                                uint16_t wu;
                                __builtin_memcpy(&wu, &w[ci], 2u);
                                HVX_Vector vx = (n == 64u) ? (*(const HVX_UVector *)(ip)) : Q6_V_vmux_QVV(q, x1e_ld_span_f16(ip, n), vzero);
                                HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu << 16) | wu));
                                alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(pr));
                                ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(pr));
                            }
                            HVX_Vector res = qf32_even_odd_to_f16(alo, ahi);
                            if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16_n(res, vzero, 0u, p->act, n);
                            if (n == 64u) hvx_storeu_f16_unaligned(optr + pos, res);
                            else x1e_vstoreu_bytes(optr + pos, res, mask_bytes);
                        }
                    }
                }
            }
        }
    }
}

typedef struct {
    uint32_t N_batch, C_in, H_in, W_in, C_out, H_out, W_out, sh, sw, ph, pw, act;
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16 *out;
    uint8_t *vtcm_scratch;
} x1e_conv3x3_qf32_ctx_t;

static __attribute__((noinline)) void x1e_conv3x3_nchw_qf32_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_conv3x3_qf32_ctx_t *p = (const x1e_conv3x3_qf32_ctx_t *)vctx;
    const HVX_Vector vzero = Q6_V_vzero();
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const size_t hw_in = (size_t)p->H_in * p->W_in;
    const size_t hw_out = (size_t)p->H_out * p->W_out;
    const size_t in_n_stride = (size_t)p->C_in * hw_in;
    const size_t out_n_stride = (size_t)p->C_out * hw_out;

    /* Fast VTCM-cached 4-C_out input-reuse path for Ci<=4 stride=2 pad=1 (e.g. cr_td op5: 3->32 480x480) */
    if (p->vtcm_scratch && p->C_in <= 4u && p->sh == 2u && p->sw == 2u && p->ph == 1u && p->pw == 1u &&
        (p->C_out & 3u) == 0u && p->N_batch * p->H_out >= nt) {
        const uint32_t total_oh = p->N_batch * p->H_out;
        const uint32_t chunk = (total_oh + nt - 1u) / nt;
        const uint32_t r0 = tid * chunk;
        uint32_t r1 = r0 + chunk;
        if (r1 > total_oh) r1 = total_oh;
        const uint32_t n_co4 = p->C_out >> 2;
        HVX_Vector *vbuf = (HVX_Vector *)(p->vtcm_scratch + (size_t)tid * 5120u);
        for (uint32_t r = r0; r < r1; ++r) {
            const uint32_t nb = r / p->H_out;
            const uint32_t oh = r - nb * p->H_out;
            const __fp16 *in_n = p->in + (size_t)nb * in_n_stride;
            __fp16 *out_n = p->out + (size_t)nb * out_n_stride;
            for (uint32_t ow = 0u; ow < p->W_out; ow += 64u) {
                const uint32_t n = (p->W_out - ow < 64u) ? (p->W_out - ow) : 64u;
                const uint32_t qoff = 2u * ow;
                const uint32_t va = (qoff < p->W_in) ? ((p->W_in - qoff >= 64u) ? 64u : (p->W_in - qoff)) : 0u;
                const uint32_t vb = (qoff + 64u < p->W_in) ? ((p->W_in - qoff - 64u >= 64u) ? 64u : (p->W_in - qoff - 64u)) : 0u;
                /* Load & unpack 3x3 input taps ONCE into per-thread on-chip VTCM vbuf */
                for (uint32_t ci = 0u; ci < p->C_in; ++ci) {
                    const __fp16 *in_c = in_n + (size_t)ci * hw_in;
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t ih = (int32_t)(oh * 2u) - 1 + (int32_t)kh;
                        HVX_Vector *vb_dst = vbuf + (ci * 3u + kh) * 3u;
                        if (ih < 0 || ih >= (int32_t)p->H_in) {
                            vb_dst[0] = vzero; vb_dst[1] = vzero; vb_dst[2] = vzero;
                            continue;
                        }
                        const __fp16 *irow = in_c + (size_t)ih * p->W_in;
                        const HVX_Vector a = (va == 64u) ? *(const HVX_UVector *)(irow + qoff)
                            : (va ? Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * va), x1e_ld_span_f16(irow + qoff, va), vzero) : vzero);
                        const HVX_Vector b = (vb == 64u) ? *(const HVX_UVector *)(irow + qoff + 64u)
                            : (vb ? Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * vb), x1e_ld_span_f16(irow + qoff + 64u, vb), vzero) : vzero);
                        const HVX_VectorPair d = Q6_W_vdeal_VVR(b, a, -2);
                        const HVX_Vector vx1 = Q6_V_lo_W(d);
                        const HVX_Vector vx2 = Q6_V_hi_W(d);
                        uint16_t prev_u = 0u;
                        if (qoff > 0u && qoff - 1u < p->W_in) __builtin_memcpy(&prev_u, irow + qoff - 1u, 2u);
                        vb_dst[0] = Q6_V_vlalign_VVR(vx2, Q6_V_vsplat_R(((uint32_t)prev_u << 16) | prev_u), 2u);
                        vb_dst[1] = vx1;
                        vb_dst[2] = vx2;
                    }
                }
                const size_t o_off = (size_t)oh * p->W_out + ow;
                for (uint32_t g = 0u; g < n_co4; ++g) {
                    const uint32_t co = g << 2;
                    const __fp16 *wt0 = p->wt + (size_t)(co + 0u) * p->C_in * 9u;
                    const __fp16 *wt1 = wt0 + (size_t)p->C_in * 9u;
                    const __fp16 *wt2 = wt1 + (size_t)p->C_in * 9u;
                    const __fp16 *wt3 = wt2 + (size_t)p->C_in * 9u;
                    HVX_Vector alo0 = vzero, ahi0 = vzero, alo1 = vzero, ahi1 = vzero;
                    HVX_Vector alo2 = vzero, ahi2 = vzero, alo3 = vzero, ahi3 = vzero;
                    if (p->bias) {
                        uint16_t bu0, bu1, bu2, bu3;
                        __builtin_memcpy(&bu0, &p->bias[co + 0u], 2u);
                        __builtin_memcpy(&bu1, &p->bias[co + 1u], 2u);
                        __builtin_memcpy(&bu2, &p->bias[co + 2u], 2u);
                        __builtin_memcpy(&bu3, &p->bias[co + 3u], 2u);
                        HVX_VectorPair bp0 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu0 << 16) | bu0), v1);
                        HVX_VectorPair bp1 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu1 << 16) | bu1), v1);
                        HVX_VectorPair bp2 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu2 << 16) | bu2), v1);
                        HVX_VectorPair bp3 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu3 << 16) | bu3), v1);
                        alo0 = Q6_V_lo_W(bp0); ahi0 = Q6_V_hi_W(bp0);
                        alo1 = Q6_V_lo_W(bp1); ahi1 = Q6_V_hi_W(bp1);
                        alo2 = Q6_V_lo_W(bp2); ahi2 = Q6_V_hi_W(bp2);
                        alo3 = Q6_V_lo_W(bp3); ahi3 = Q6_V_hi_W(bp3);
                    }
                    const uint32_t n_taps = p->C_in * 9u;
                    for (uint32_t t = 0u; t < n_taps; ++t) {
                        const HVX_Vector vx = vbuf[t];
                        uint16_t u0, u1, u2, u3;
                        __builtin_memcpy(&u0, &wt0[t], 2u);
                        __builtin_memcpy(&u1, &wt1[t], 2u);
                        __builtin_memcpy(&u2, &wt2[t], 2u);
                        __builtin_memcpy(&u3, &wt3[t], 2u);
                        HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)u0 << 16) | u0));
                        HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)u1 << 16) | u1));
                        HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)u2 << 16) | u2));
                        HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)u3 << 16) | u3));
                        alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p0)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p0));
                        alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p1)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p1));
                        alo2 = Q6_Vqf32_vadd_Vqf32Vqf32(alo2, Q6_V_lo_W(p2)); ahi2 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi2, Q6_V_hi_W(p2));
                        alo3 = Q6_Vqf32_vadd_Vqf32Vqf32(alo3, Q6_V_lo_W(p3)); ahi3 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi3, Q6_V_hi_W(p3));
                    }
                    HVX_Vector res[4] = {
                        qf32_even_odd_to_f16(alo0, ahi0),
                        qf32_even_odd_to_f16(alo1, ahi1),
                        qf32_even_odd_to_f16(alo2, ahi2),
                        qf32_even_odd_to_f16(alo3, ahi3)
                    };
                    for (uint32_t k = 0u; k < 4u; ++k) {
                        if (p->act != X1E_NPU_ACT_NONE) res[k] = hmx_vec_add_bias_act_f16_n(res[k], vzero, 0u, p->act, n);
                        __fp16 *optr = out_n + (size_t)(co + k) * hw_out + o_off;
                        if (n == 64u) hvx_storeu_f16_unaligned(optr, res[k]);
                        else x1e_vstoreu_bytes(optr, res[k], 2u * n);
                    }
                }
            }
        }
        return;
    }

    const uint32_t n_co2 = (p->C_out + 1u) >> 1;
    const uint32_t total_g2 = p->N_batch * n_co2;
    const uint32_t split_co = (total_g2 >= 4u) ? 1u : 0u;
    const uint32_t n_work = split_co ? total_g2 : p->H_out;
    const uint32_t chunk = (n_work + nt - 1u) / nt;
    const uint32_t w0 = tid * chunk;
    const uint32_t w1 = (w0 + chunk < n_work) ? (w0 + chunk) : n_work;
    if (w0 >= w1) return;

    for (uint32_t wi = w0; wi < w1; ++wi) {
        const uint32_t nb0 = split_co ? (wi / n_co2) : 0u;
        const uint32_t nb1 = split_co ? (nb0 + 1u) : p->N_batch;
        const uint32_t g0  = split_co ? (wi % n_co2) : 0u;
        const uint32_t g1  = split_co ? (g0 + 1u) : n_co2;
        const uint32_t oh0 = split_co ? 0u : wi;
        const uint32_t oh1 = split_co ? p->H_out : (wi + 1u);
        for (uint32_t nb = nb0; nb < nb1; ++nb) {
            const __fp16 *in_n = p->in + (size_t)nb * in_n_stride;
            __fp16 *out_n = p->out + (size_t)nb * out_n_stride;
            for (uint32_t g = g0; g < g1; ++g) {
                const uint32_t co0 = g << 1;
                const uint32_t has_co1 = (co0 + 1u < p->C_out) ? 1u : 0u;
                const __fp16 *wt0 = p->wt + (size_t)co0 * p->C_in * 9u;
                const __fp16 *wt1 = has_co1 ? (wt0 + (size_t)p->C_in * 9u) : NULL;
                __fp16 *out0 = out_n + (size_t)co0 * hw_out;
                __fp16 *out1 = has_co1 ? (out0 + hw_out) : NULL;
                HVX_Vector bl0 = vzero, bh0 = vzero, bl1 = vzero, bh1 = vzero;
                if (p->bias) {
                    uint16_t bu0;
                    __builtin_memcpy(&bu0, &p->bias[co0], 2u);
                    HVX_VectorPair bp0 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu0 << 16) | bu0), v1);
                    bl0 = Q6_V_lo_W(bp0); bh0 = Q6_V_hi_W(bp0);
                    if (has_co1) {
                        uint16_t bu1;
                        __builtin_memcpy(&bu1, &p->bias[co0 + 1u], 2u);
                        HVX_VectorPair bp1 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu1 << 16) | bu1), v1);
                        bl1 = Q6_V_lo_W(bp1); bh1 = Q6_V_hi_W(bp1);
                    }
                }
                for (uint32_t oh = oh0; oh < oh1; ++oh) {
                    for (uint32_t ow = 0u; ow < p->W_out; ow += 64u) {
                        const uint32_t n = (p->W_out - ow < 64u) ? (p->W_out - ow) : 64u;
                        const uint32_t fast_s1 = (n == 64u && p->sw == 1u && p->pw == 1u && ow >= 1u && (ow + 64u) < p->W_in);
                        const uint32_t fast_s2 = (n == 64u && p->sw == 2u && p->pw == 1u && ow >= 1u && (2u * ow + 128u) < p->W_in);
                        HVX_Vector alo0 = bl0, ahi0 = bh0, alo1 = bl1, ahi1 = bh1;
                        for (uint32_t ci = 0u; ci < p->C_in; ++ci) {
                            const __fp16 *in_c = in_n + (size_t)ci * hw_in;
                            const __fp16 *w0_ci = wt0 + (size_t)ci * 9u;
                            const __fp16 *w1_ci = has_co1 ? (wt1 + (size_t)ci * 9u) : NULL;
                            for (uint32_t kh = 0u; kh < 3u; ++kh) {
                                int32_t ih = (int32_t)(oh * p->sh) - (int32_t)p->ph + (int32_t)kh;
                                if (ih < 0 || ih >= (int32_t)p->H_in) continue;
                                const __fp16 *irow = in_c + (size_t)ih * p->W_in;
                                const __fp16 *w0r = w0_ci + kh * 3u;
                                const __fp16 *w1r = has_co1 ? (w1_ci + kh * 3u) : NULL;
                                HVX_Vector vx0, vx1, vx2;
                                if (fast_s1) {
                                    vx0 = (*(const HVX_UVector *)(irow + ow - 1u));
                                    vx1 = (*(const HVX_UVector *)(irow + ow));
                                    vx2 = (*(const HVX_UVector *)(irow + ow + 1u));
                                } else if (fast_s2) {
                                    const HVX_Vector a = (*(const HVX_UVector *)(irow + 2u * ow));
                                    const HVX_Vector b = (*(const HVX_UVector *)(irow + 2u * ow + 64u));
                                    const HVX_VectorPair d = Q6_W_vdeal_VVR(b, a, -2);
                                    uint16_t prev_u;
                                    __builtin_memcpy(&prev_u, irow + 2u * ow - 1u, 2u);
                                    vx1 = Q6_V_lo_W(d);
                                    vx2 = Q6_V_hi_W(d);
                                    vx0 = Q6_V_vlalign_VVR(vx2, Q6_V_vsplat_R(((uint32_t)prev_u << 16) | prev_u), 2u);
                                } else {
                                    vx0 = x1e_conv_row_gather(irow, p->W_in, p->sw, (int32_t)ow, 0 - (int32_t)p->pw, n);
                                    vx1 = x1e_conv_row_gather(irow, p->W_in, p->sw, (int32_t)ow, 1 - (int32_t)p->pw, n);
                                    vx2 = x1e_conv_row_gather(irow, p->W_in, p->sw, (int32_t)ow, 2 - (int32_t)p->pw, n);
                                }
                                uint16_t u00, u01, u02;
                                __builtin_memcpy(&u00, &w0r[0], 2u);
                                __builtin_memcpy(&u01, &w0r[1], 2u);
                                __builtin_memcpy(&u02, &w0r[2], 2u);
                                HVX_VectorPair p00 = Q6_Wqf32_vmpy_VhfVhf(vx0, Q6_V_vsplat_R(((uint32_t)u00 << 16) | u00));
                                HVX_VectorPair p01 = Q6_Wqf32_vmpy_VhfVhf(vx1, Q6_V_vsplat_R(((uint32_t)u01 << 16) | u01));
                                HVX_VectorPair p02 = Q6_Wqf32_vmpy_VhfVhf(vx2, Q6_V_vsplat_R(((uint32_t)u02 << 16) | u02));
                                alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p00)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p00));
                                alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p01)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p01));
                                alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p02)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p02));
                                if (has_co1) {
                                    uint16_t u10, u11, u12;
                                    __builtin_memcpy(&u10, &w1r[0], 2u);
                                    __builtin_memcpy(&u11, &w1r[1], 2u);
                                    __builtin_memcpy(&u12, &w1r[2], 2u);
                                    HVX_VectorPair p10 = Q6_Wqf32_vmpy_VhfVhf(vx0, Q6_V_vsplat_R(((uint32_t)u10 << 16) | u10));
                                    HVX_VectorPair p11 = Q6_Wqf32_vmpy_VhfVhf(vx1, Q6_V_vsplat_R(((uint32_t)u11 << 16) | u11));
                                    HVX_VectorPair p12 = Q6_Wqf32_vmpy_VhfVhf(vx2, Q6_V_vsplat_R(((uint32_t)u12 << 16) | u12));
                                    alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p10)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p10));
                                    alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p11)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p11));
                                    alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p12)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p12));
                                }
                            }
                        }
                        HVX_Vector res0 = qf32_even_odd_to_f16(alo0, ahi0);
                        if (p->act != X1E_NPU_ACT_NONE) res0 = hmx_vec_add_bias_act_f16_n(res0, vzero, 0u, p->act, n);
                        if (n == 64u) hvx_storeu_f16_unaligned(out0 + (size_t)oh * p->W_out + ow, res0);
                        else x1e_vstoreu_bytes(out0 + (size_t)oh * p->W_out + ow, res0, 2u * n);
                        if (has_co1) {
                            HVX_Vector res1 = qf32_even_odd_to_f16(alo1, ahi1);
                            if (p->act != X1E_NPU_ACT_NONE) res1 = hmx_vec_add_bias_act_f16_n(res1, vzero, 0u, p->act, n);
                            if (n == 64u) hvx_storeu_f16_unaligned(out1 + (size_t)oh * p->W_out + ow, res1);
                            else x1e_vstoreu_bytes(out1 + (size_t)oh * p->W_out + ow, res1, 2u * n);
                        }
                    }
                }
            }
        }
    }
}

typedef struct {
    uint32_t N_batch, C_in, H_in, W_in, C_out, H_out, W_out, act;
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16 *out;
} x1e_conv1x1_s2_qf32_ctx_t;

static __attribute__((noinline, minsize)) void x1e_conv1x1_s2_qf32_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_conv1x1_s2_qf32_ctx_t *p = (const x1e_conv1x1_s2_qf32_ctx_t *)vctx;
    const uint32_t n_co2 = (p->C_out + 1u) >> 1;
    const uint32_t total_g2 = p->N_batch * n_co2;
    const uint32_t split_co = (total_g2 >= 4u) ? 1u : 0u;
    const uint32_t n_work = split_co ? total_g2 : p->H_out;
    const uint32_t chunk = (n_work + nt - 1u) / nt;
    const uint32_t w0 = tid * chunk;
    const uint32_t w1 = (w0 + chunk < n_work) ? (w0 + chunk) : n_work;
    if (w0 >= w1) return;
    const size_t hw_in = (size_t)p->H_in * p->W_in;
    const size_t hw_out = (size_t)p->H_out * p->W_out;
    const size_t in_n_stride = (size_t)p->C_in * hw_in;
    const size_t out_n_stride = (size_t)p->C_out * hw_out;
    const HVX_Vector vzero = Q6_V_vzero();
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);

    for (uint32_t wi = w0; wi < w1; ++wi) {
        const uint32_t nb0 = split_co ? (wi / n_co2) : 0u;
        const uint32_t nb1 = split_co ? (nb0 + 1u) : p->N_batch;
        const uint32_t g0  = split_co ? (wi % n_co2) : 0u;
        const uint32_t g1  = split_co ? (g0 + 1u) : n_co2;
        const uint32_t oh0 = split_co ? 0u : wi;
        const uint32_t oh1 = split_co ? p->H_out : (wi + 1u);
        for (uint32_t nb = nb0; nb < nb1; ++nb) {
            const __fp16 *in_n = p->in + (size_t)nb * in_n_stride;
            __fp16 *out_n = p->out + (size_t)nb * out_n_stride;
            for (uint32_t g = g0; g < g1; ++g) {
                const uint32_t co0 = g << 1;
                const uint32_t has_co1 = (co0 + 1u < p->C_out) ? 1u : 0u;
                const __fp16 *wt0 = p->wt + (size_t)co0 * p->C_in;
                const __fp16 *wt1 = has_co1 ? (wt0 + p->C_in) : NULL;
                __fp16 *out0 = out_n + (size_t)co0 * hw_out;
                __fp16 *out1 = has_co1 ? (out0 + hw_out) : NULL;
                HVX_Vector bl0 = vzero, bh0 = vzero, bl1 = vzero, bh1 = vzero;
                if (p->bias) {
                    uint16_t bu0;
                    __builtin_memcpy(&bu0, &p->bias[co0], 2u);
                    HVX_VectorPair bp0 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu0 << 16) | bu0), v1);
                    bl0 = Q6_V_lo_W(bp0); bh0 = Q6_V_hi_W(bp0);
                    if (has_co1) {
                        uint16_t bu1;
                        __builtin_memcpy(&bu1, &p->bias[co0 + 1u], 2u);
                        HVX_VectorPair bp1 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)bu1 << 16) | bu1), v1);
                        bl1 = Q6_V_lo_W(bp1); bh1 = Q6_V_hi_W(bp1);
                    }
                }
                for (uint32_t oh = oh0; oh < oh1; ++oh) {
                    const size_t row_off = (size_t)(2u * oh) * p->W_in;
                    for (uint32_t ow = 0u; ow < p->W_out; ow += 64u) {
                        const uint32_t n = (p->W_out - ow < 64u) ? (p->W_out - ow) : 64u;
                        const uint32_t fast_s2 = (n == 64u && (2u * ow + 128u) <= p->W_in);
                        HVX_Vector alo0 = bl0, ahi0 = bh0, alo1 = bl1, ahi1 = bh1;
                        for (uint32_t ci = 0u; ci < p->C_in; ++ci) {
                            const __fp16 *irow = in_n + (size_t)ci * hw_in + row_off;
                            HVX_Vector vx;
                            if (fast_s2) {
                                const HVX_Vector a = (*(const HVX_UVector *)(irow + 2u * ow));
                                const HVX_Vector b = (*(const HVX_UVector *)(irow + 2u * ow + 64u));
                                vx = Q6_V_lo_W(Q6_W_vdeal_VVR(b, a, -2));
                            } else {
                                vx = x1e_conv_row_gather(irow, p->W_in, 2u, (int32_t)ow, 0, n);
                            }
                            uint16_t wu0;
                            __builtin_memcpy(&wu0, &wt0[ci], 2u);
                            HVX_VectorPair pr0 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0));
                            alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(pr0));
                            ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(pr0));
                            if (has_co1) {
                                uint16_t wu1;
                                __builtin_memcpy(&wu1, &wt1[ci], 2u);
                                HVX_VectorPair pr1 = Q6_Wqf32_vmpy_VhfVhf(vx, Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1));
                                alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(pr1));
                                ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(pr1));
                            }
                        }
                        HVX_Vector res0 = qf32_even_odd_to_f16(alo0, ahi0);
                        if (p->act != X1E_NPU_ACT_NONE) res0 = hmx_vec_add_bias_act_f16_n(res0, vzero, 0u, p->act, n);
                        if (n == 64u) hvx_storeu_f16_unaligned(out0 + (size_t)oh * p->W_out + ow, res0);
                        else x1e_vstoreu_bytes(out0 + (size_t)oh * p->W_out + ow, res0, 2u * n);
                        if (has_co1) {
                            HVX_Vector res1 = qf32_even_odd_to_f16(alo1, ahi1);
                            if (p->act != X1E_NPU_ACT_NONE) res1 = hmx_vec_add_bias_act_f16_n(res1, vzero, 0u, p->act, n);
                            if (n == 64u) hvx_storeu_f16_unaligned(out1 + (size_t)oh * p->W_out + ow, res1);
                            else x1e_vstoreu_bytes(out1 + (size_t)oh * p->W_out + ow, res1, 2u * n);
                        }
                    }
                }
            }
        }
    }
}

/* HMX Conv2D driver (arbitrary NCHW or NHWC, weight in [C_out, C_in, KH, KW] or [C_out, KH, KW, C_in]) */
static __attribute__((noinline, minsize)) int x1e_hmx_conv2d_f16(uint8_t *vtcm_base, uint32_t scratch_cap, x1e_pool_run_fn_t pool_run_fn,
                                     uint32_t N_batch, uint32_t C_in, uint32_t H_in, uint32_t W_in,
                                     uint32_t C_out, uint32_t KH, uint32_t KW,
                                     uint32_t stride_h, uint32_t stride_w,
                                     uint32_t pad_h, uint32_t pad_w, uint32_t dil_h, uint32_t dil_w,
                                     uint32_t H_out, uint32_t W_out, uint32_t flags,
                                     const __fp16 *in, const __fp16 *wt, const __fp16 *bias, __fp16 *out) {
    const uint32_t nhwc = (flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u;
    const uint32_t prepackedW = (flags & X1E_NPU_GEMM_FLAG_B_PREPACKED) ? 1u : 0u;
    const uint32_t act  = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;
    const uint32_t K_col = C_in * KH * KW;
    const uint32_t HW_out = H_out * W_out;
    const uint32_t P_tot = N_batch * HW_out;
    if (!vtcm_base || K_col == 0u || C_out == 0u || P_tot == 0u) return -1;

    /* NOTE: 1x1x1 SE layers stay on HMX GEMM + fast tail unpack (fp32 GEMV caused a minor ULP drift
     * on sparse table_score DualProbe boundary); fast tail unpack avoids dead-lane scalar activations. */
    /* Small-C_out (<=4) 1x1 NCHW convs or explicit QF32 1x1: 4-thread HVX QF32 accumulator */
    if (!nhwc && !prepackedW && !(flags & (X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_CONV_FLAG_IN_TILE_NC | X1E_NPU_CONV_FLAG_OUT_TILE_NC)) &&
        KH == 1u && KW == 1u && stride_h == 1u && stride_w == 1u && pad_h == 0u && pad_w == 0u &&
        (((flags & X1E_NPU_CONV_FLAG_QF32) != 0u) || (N_batch == 1u && C_out <= 4u && C_in <= 32u && HW_out >= 128u))) {
        x1e_conv1x1_small_ctx_t sc = { N_batch, C_in, C_out, HW_out, act, in, wt, bias, out };
        if (HW_out == 1u && (size_t)N_batch * C_out * C_in < 8192u)
            x1e_conv1x1_nchw_small_worker(0u, 1u, &sc);
        else
            pool_run_fn(4u, x1e_conv1x1_nchw_small_worker, &sc);
        return 0;
    }

    /* 1x1 stride=2 pad=0 NCHW explicit QF32 */
    if (!nhwc && !prepackedW && !(flags & X1E_NPU_CONV_FLAG_A_PREPACKED) &&
        KH == 1u && KW == 1u && stride_h == 2u && stride_w == 2u && pad_h == 0u && pad_w == 0u &&
        ((flags & X1E_NPU_CONV_FLAG_QF32) != 0u)) {
        x1e_conv1x1_s2_qf32_ctx_t s2 = { N_batch, C_in, H_in, W_in, C_out, H_out, W_out, act, in, wt, bias, out };
        pool_run_fn(4u, x1e_conv1x1_s2_qf32_worker, &s2);
        return 0;
    }

    /* 3x3 NCHW HVX QF32 accumulator (for small Ci<=4 or explicit QF32 layers) */
    if (!nhwc && !prepackedW && !(flags & (X1E_NPU_CONV_FLAG_KW_PADDED | X1E_NPU_CONV_FLAG_A_PREPACKED)) &&
        KH == 3u && KW == 3u && dil_h == 1u && dil_w == 1u &&
        (stride_h == 1u || stride_h == 2u) && (stride_w == 1u || stride_w == 2u) &&
        pad_h <= 1u && pad_w <= 1u &&
        (((flags & X1E_NPU_CONV_FLAG_QF32) != 0u) || C_in <= 4u)) {
        x1e_conv3x3_qf32_ctx_t c3 = { N_batch, C_in, H_in, W_in, C_out, H_out, W_out,
                                      stride_h, stride_w, pad_h, pad_w, act, in, wt, bias, out,
                                      vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF };
        pool_run_fn(4u, x1e_conv3x3_nchw_qf32_worker, &c3);
        return 0;
    }

    /* NCHW with raw weights: weights-as-A orientation writes NCHW rows directly (any K_col) */
    if (!nhwc && !prepackedW && !(flags & X1E_NPU_CONV_FLAG_IN_TILE_NC) &&
        !(KH == 1u && KW == 1u && stride_h == 1u && stride_w == 1u && pad_h == 0u && pad_w == 0u && N_batch == 1u)) {
        int rc = x1e_hmx_conv2d_nchw_t(vtcm_base, scratch_cap, pool_run_fn, N_batch, C_in, H_in, W_in,
                                       C_out, KH, KW, stride_h, stride_w, pad_h, pad_w, dil_h, dil_w,
                                       H_out, W_out, act, 1u, (flags & X1E_NPU_CONV_FLAG_KW_PADDED) ? 1u : 0u,
                                       (flags & X1E_NPU_CONV_FLAG_A_PREPACKED) ? ((flags & X1E_NPU_CONV_FLAG_IG3) ? 2u : 1u) : 0u,
                                       (flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) ? 1u : 0u,
                                       in, wt, bias, out);
        if (rc != -100) return rc;
    }
    if (flags & X1E_NPU_CONV_FLAG_KW_PADDED) return -101; /* padded weights: no other path understands them */
    if (K_col > 2048u) return -1;

    /* Fast 1x1 path (zero im2col!): */
    if (KH == 1u && KW == 1u && stride_h == 1u && stride_w == 1u && pad_h == 0u && pad_w == 0u) {
        if (nhwc) {
            /* A[P_tot, C_in] * wt^T[C_out, C_in] -> C[P_tot, C_out] */
            return x1e_hmx_gemm_f16(vtcm_base, scratch_cap, pool_run_fn,
                                    P_tot, C_out, C_in,
                                    X1E_NPU_GEMM_FLAG_TRANSB | (prepackedW ? X1E_NPU_GEMM_FLAG_B_PREPACKED : 0u) | X1E_NPU_FLAG_WITH_ACT(act),
                                    in, wt, bias, 0u, out);
        } else if (N_batch == 1u && !prepackedW) {
            /* NCHW 1x1: wt[C_out, C_in] * in[C_in, N_eff] -> out[C_out, N_eff], bias_per_row=1 */
            const uint32_t tile_row = (flags & X1E_NPU_CONV_FLAG_TILE_ROW) ? 1u : 0u;
            const uint32_t nt_row = (W_out + 31u) >> 5;
            const uint32_t N_eff = tile_row ? (H_out * (nt_row << 5)) : HW_out;
            int rc = x1e_hmx_gemm_f16_ex(vtcm_base, scratch_cap, pool_run_fn,
                                         C_out, N_eff, C_in,
                                         X1E_NPU_FLAG_WITH_ACT(act) | (flags & (X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_CONV_FLAG_IN_TILE_NC | X1E_NPU_CONV_FLAG_OUT_TILE_NC)),
                                         wt, in, bias, 1u, out, tile_row ? H_out : 1u, tile_row ? W_out : HW_out);
            if (rc == 0 && tile_row && (flags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) && (W_out & 31u) != 0u && bias != NULL) {
                x1e_tile_nc_zero_tail_ctx_t zctx = { out, H_out, nt_row, (C_out + 31u) >> 5, W_out & 31u };
                pool_run_fn((H_out >= 4u) ? 4u : 1u, x1e_tile_nc_zero_rowtail_worker, &zctx);
            }
            return rc;
        }
    }

    /* General KxK: im2col in VTCM -> HMX GEMM [P_blk, K_col] x wt^T[C_out, K_col] */
    const uint32_t n_kt = (K_col + 31u) >> 5;
    const uint32_t K_pad = n_kt * 32u;
    uint32_t P_blk = (P_tot > 512u) ? 512u : ((P_tot + 31u) & ~31u);
    uint32_t OC_blk = (C_out > 512u) ? 512u : ((C_out + 31u) & ~31u);
    const size_t tid_scratch_bytes = 32768u;
    const uint32_t need_tmp = nhwc ? 0u : 1u;
    while (P_blk > 32u || OC_blk > 32u) {
        size_t need = ((size_t)P_blk * K_pad + (size_t)OC_blk * K_pad + (1u + need_tmp) * (size_t)P_blk * OC_blk) * 2u + tid_scratch_bytes + 8192u;
        if (need <= scratch_cap) break;
        if (OC_blk > 64u && OC_blk > C_out) OC_blk >>= 1;
        else if (P_blk > 64u) P_blk >>= 1;
        else if (OC_blk > 32u) OC_blk >>= 1;
        else P_blk >>= 1;
    }
    if (((size_t)P_blk * K_pad + (size_t)OC_blk * K_pad + (1u + need_tmp) * (size_t)P_blk * OC_blk) * 2u + tid_scratch_bytes + 8192u > scratch_cap) return -2;

    uint8_t *vtcm_scales = vtcm_base;
    __fp16  *tid_scratch = (__fp16 *)(vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF);
    uint8_t *vtcm_A = (uint8_t *)tid_scratch + tid_scratch_bytes;
    uint8_t *vtcm_B = vtcm_A + (size_t)P_blk * K_pad * 2u;
    uint8_t *vtcm_C = vtcm_B + (size_t)OC_blk * K_pad * 2u;
    __fp16  *vtcm_tmp_out = (__fp16 *)(vtcm_C + (size_t)P_blk * OC_blk * 2u); /* used if !nhwc */
    const uint32_t single_oc_blk = (OC_blk >= C_out) ? 1u : 0u;
    int wt_packed_once = 0;

    for (uint32_t p0 = 0u; p0 < P_tot; p0 += P_blk) {
        const uint32_t p_cur = (P_tot - p0 < P_blk) ? (P_tot - p0) : P_blk;
        const uint32_t n_mt = (p_cur + 31u) >> 5;
        hmx_im2col_pack_ctx_t ictx = {
            in, (__fp16 *)vtcm_A, tid_scratch, nhwc,
            N_batch, C_in, H_in, W_in, KH, KW, stride_h, stride_w, pad_h, pad_w, dil_h, dil_w,
            H_out, W_out, p0, p_cur, K_col, n_kt
        };
        X1E_PH_BEGIN();
        pool_run_fn((n_mt >= 2u || p_cur >= 8u) ? 4u : 1u, hmx_im2col_pack_worker, &ictx);
        X1E_PH_MARK(4);

        for (uint32_t oc0 = 0u; oc0 < C_out; oc0 += OC_blk) {
            const uint32_t oc_cur = (C_out - oc0 < OC_blk) ? (C_out - oc0) : OC_blk;
            const uint32_t n_nt = (oc_cur + 31u) >> 5;

            if (!wt_packed_once) {
                if (prepackedW) {
                    hmx_copy_4t_ctx_t cctx = {
                        vtcm_B,
                        (const uint8_t *)(wt + (size_t)(oc0 >> 5) * n_kt * X1E_HMX_TILE_ELMS),
                        (size_t)n_nt * n_kt * X1E_HMX_TILE_BYTES
                    };
                    pool_run_fn((cctx.bytes >= 16384u) ? 4u : 1u, hmx_copy_4t_worker, &cctx);
                } else {
                    hmx_pack_trans_ctx_t wctx = { wt, (__fp16 *)vtcm_B, C_out, K_col, K_col, oc0, oc_cur, n_kt };
                    pool_run_fn((n_nt >= 4u) ? 4u : n_nt, hmx_pack_trans_worker, &wctx);
                }
                if (single_oc_blk) wt_packed_once = 1;
            }
            X1E_PH_MARK(5);

            const uint32_t hw_relu = (!bias && act == X1E_NPU_ACT_RELU) ? 1u : 0u;
            hmx_exec_tiles_gemm_f16(vtcm_A, vtcm_B, vtcm_C, vtcm_scales, n_mt, n_nt, n_kt, hw_relu);
            X1E_PH_MARK(2);

            if (nhwc) {
                hmx_unpack_ctx_t uctx = {
                    (const __fp16 *)vtcm_C, out, bias, 0u,
                    P_tot, C_out, C_out, p0, p_cur, oc0, oc_cur, n_nt, hw_relu ? X1E_NPU_ACT_NONE : act
                };
                pool_run_fn((p_cur >= 8u) ? 4u : 1u, hmx_unpack_worker, &uctx);
            } else {
                /* Unpack [p_cur, oc_cur] into vtcm_tmp_out, then transpose scatter to NCHW out */
                hmx_unpack_ctx_t uctx = {
                    (const __fp16 *)vtcm_C, vtcm_tmp_out, bias ? (bias + oc0) : NULL, 0u,
                    p_cur, oc_cur, oc_cur, 0u, p_cur, 0u, oc_cur, n_nt, hw_relu ? X1E_NPU_ACT_NONE : act
                };
                pool_run_fn((p_cur >= 8u) ? 4u : 1u, hmx_unpack_worker, &uctx);
                X1E_PH_MARK(3);
                for (uint32_t l = 0u; l < p_cur; ++l) {
                    const uint32_t gp = p0 + l;
                    const uint32_t nb = gp / HW_out;
                    const uint32_t hw = gp % HW_out;
                    const __fp16 *sr = vtcm_tmp_out + (size_t)l * oc_cur;
                    __fp16 *ob = out + (size_t)nb * C_out * HW_out + hw;
                    for (uint32_t c = 0u; c < oc_cur; ++c) {
                        ob[(size_t)(oc0 + c) * HW_out] = sr[c];
                    }
                }
                X1E_PH_MARK(6);
            }
        }
    }
    return 0;
}

/* ==================== W8A8 INT8 HMX Support ==================== */
/* References MIT ggml-hexagon/htp/hmx-w8a8-utils.h
 * Note: M8_mxmem2_bias consumes 512B (4 HVX vectors): vec[0..1] for top 32 rows, vec[2..3] for bottom 32 rows.
 * Emit two separate 512B bias blocks: [0..511]=exp_hi, [512..1023]=exp_lo. */
static inline void x1e_w8a8_emit_bias_zp0(uint8_t *vtcm_bias_1k, uint32_t shift_p, int32_t zp_bias) {
    HVX_Vector *bp = (HVX_Vector *)vtcm_bias_1k;
    uint32_t exp_hi = (16u - shift_p) << 10;
    uint32_t exp_lo = (24u - shift_p) << 10;
    int32_t rnd = (shift_p > 0u) ? (1 << (shift_p - 1u)) : 0;
    int32_t ib = (32768 << shift_p) + rnd + zp_bias;
    HVX_Vector v_ehi = Q6_V_vsplat_R(exp_hi);
    HVX_Vector v_elo = Q6_V_vsplat_R(exp_lo);
    HVX_Vector v_ib  = Q6_V_vsplat_R((uint32_t)ib);
    bp[0] = v_ehi; bp[1] = v_ib;
    bp[2] = v_ehi; bp[3] = v_ib;
    bp[4] = v_elo; bp[5] = v_ib;
    bp[6] = v_elo; bp[7] = v_ib;
}

/* Pack quantized UINT8 activations [m_cur, K] into top 32 rows (rg=0..7) of :sm [row32_blk][k32_tile][2048B] */
static inline void x1e_w8a8_pack_u8_tiles(uint8_t *tiles_out, const uint8_t *A_u8,
                                          uint32_t m_start, uint32_t m_cur, uint32_t K, uint32_t stride) {
    const uint32_t n_kt  = (K + 31u) >> 5;
    const uint32_t n_r32 = (m_cur + 31u) >> 5;
    __builtin_memset(tiles_out, 0, (size_t)n_r32 * n_kt * 2048u);
    for (uint32_t r = 0u; r < m_cur; r += 4u) {
        const uint32_t r32 = r >> 5;
        const uint32_t rg  = (r & 31u) >> 2;
        for (uint32_t kt = 0u; kt < n_kt; ++kt) {
            uint8_t *dst_vec = tiles_out + ((size_t)r32 * n_kt + kt) * 2048u + rg * 128u;
            const uint32_t k0 = kt * 32u;
            const uint32_t rem = (k0 < K) ? ((K - k0 >= 32u) ? 32u : (K - k0)) : 0u;
            for (uint32_t c = 0u; c < 32u; ++c) {
                for (uint32_t j = 0u; j < 4u; ++j) {
                    dst_vec[c * 4u + j] = (r + j < m_cur && c < rem)
                                        ? A_u8[(size_t)(m_start + r + j) * stride + k0 + c] : 0u;
                }
            }
        }
    }
}

/* Pack INT8 weights [K, N] (if !transB) or [N, K] (if transB) -> [n_tile32][k_tile32][1024B] */
static inline void x1e_w8a8_pack_s8_tiles(int8_t *tiles_out, const int8_t *B_s8,
                                          uint32_t N, uint32_t K, uint32_t transB) {
    const uint32_t n_kt = (K + 31u) >> 5;
    const uint32_t n_nt = (N + 31u) >> 5;
    for (uint32_t nt = 0u; nt < n_nt; ++nt) {
        for (uint32_t kt = 0u; kt < n_kt; ++kt) {
            int8_t *tile = tiles_out + ((size_t)nt * n_kt + kt) * 1024u;
            for (uint32_t k4 = 0u; k4 < 8u; ++k4) {
                int8_t *dst4 = tile + k4 * 128u;
                for (uint32_t c = 0u; c < 32u; ++c) {
                    const uint32_t col = nt * 32u + c;
                    for (uint32_t sub = 0u; sub < 4u; ++sub) {
                        const uint32_t k = kt * 32u + k4 * 4u + sub;
                        int8_t v = 0;
                        if (col < N && k < K) {
                            v = transB ? B_s8[(size_t)col * K + k] : B_s8[(size_t)k * N + col];
                        }
                        dst4[c * 4u + sub] = v;
                    }
                }
            }
        }
    }
}

/* Unpack W8A8 :sm output top 32 rows (rg=0..7) per 4096B block -> FP16 */
static inline void x1e_w8a8_unpack_hilo_to_f16(const uint8_t *vtcm_out, __fp16 *dst_f16,
                                               uint32_t m_start, uint32_t m_cur,
                                               const float *row_scale, const float *col_scale,
                                               const __fp16 *bias, uint32_t shift_p,
                                               uint32_t N, uint32_t act) {
    const uint32_t n_r32 = (m_cur + 31u) >> 5;
    const uint32_t n_nt  = (N + 31u) >> 5;
    const int32_t scale_i = (1 << shift_p);

    for (uint32_t r32 = 0u; r32 < n_r32; ++r32) {
        for (uint32_t nt = 0u; nt < n_nt; ++nt) {
            const uint8_t *p_hi = vtcm_out + ((size_t)r32 * n_nt + nt) * 4096u;
            const uint8_t *p_lo = p_hi + 2048u;
            for (uint32_t rg = 0u; rg < 8u; ++rg) {
                const uint8_t *vh = p_hi + rg * 128u;
                const uint8_t *vl = p_lo + rg * 128u;
                for (uint32_t q = 0u; q < 4u; ++q) {
                    const uint32_t r_local = r32 * 32u + rg * 4u + q;
                    if (r_local >= m_cur) break;
                    const uint32_t r = m_start + r_local;
                    const float rs = row_scale ? row_scale[r_local] : 1.0f;
                    __fp16 *dr = dst_f16 + (size_t)r * N + nt * 32u;
                    const uint32_t c_lim = (N - nt * 32u >= 32u) ? 32u : (N - nt * 32u);
                    for (uint32_t c = 0u; c < c_lim; ++c) {
                        uint8_t hb = vh[c * 4u + q] ^ 0x80u;
                        uint8_t lb = vl[c * 4u + q];
                        int16_t s16 = (int16_t)(((uint16_t)hb << 8) | (uint16_t)lb);
                        int32_t acc_approx = (int32_t)s16 * scale_i;
                        float cs = col_scale ? col_scale[nt * 32u + c] : 1.0f;
                        float val = (float)acc_approx * rs * cs;
                        if (bias) val += (float)bias[nt * 32u + c];
                        if (act != X1E_NPU_ACT_NONE) val = x1e_apply_act(val, act);
                        dr[c] = (__fp16)val;
                    }
                }
            }
        }
    }
}

#endif /* X1E_NPU_HMX_OPS_H */
