/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * npu_graph.h: 4-thread HVX DWConv3x3, HMX W8A8 INT8, elementwise/norm/pool/resize,
 * and 8 MB VTCM EXEC_GRAPH bytecode executor for Snapdragon X Elite CDSP.
 */
#ifndef X1E_NPU_GRAPH_H
#define X1E_NPU_GRAPH_H

#include "npu_hmx_ops.h"

/* Forward declarations from npu_skel.c */
static inline void l2flush_range(void *addr, size_t size);
static inline HVX_Vector qf32_even_odd_to_f16(HVX_Vector acc_even_qf32, HVX_Vector acc_odd_qf32);
static inline float x1e_h2f(uint16_t h);
static inline uint16_t x1e_f2h(float x);

/* ==================== Fast 4-Thread HVX DWConv3x3 (NCHW + NHWC) ==================== */

typedef struct {
    uint32_t C, H, W, stride, pad, act, H_out, W_out, nhwc, N_batch;
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16 *out;
    /* Route-2 row-band tiling: VTCM staging area (NULL = off; input already in VTCM or no scratch) */
    uint8_t *stage;
    uint32_t stage_bytes;
    /* Row-window mode (cross-layer cascade; all 0 = whole tensor): input rows live at
     * in + ch*in_ch_stride + (ih - row_base)*W (only ih in [0,H) is read); output rows oh in [oh_a, oh_b)
     * go to out + ch*out_ch_stride + (oh - oh_a)*W_out. band_rows forces the band height, no_pf skips l2fetch. */
    uint32_t in_ch_stride, out_ch_stride, oh_a, oh_b, band_rows, no_pf;
    int32_t row_base;
} dwconv3_v2_ctx_t;

static __attribute__((noinline, minsize)) void dwconv3_v2_nhwc_worker(
    uint32_t tid, uint32_t nt, const dwconv3_v2_ctx_t *p, uint32_t HW_in, uint32_t HW_out) {
        const uint32_t P = p->N_batch * HW_out;
        const uint32_t chunk = (P + nt - 1u) / nt;
        const uint32_t ps = tid * chunk;
        uint32_t pe = ps + chunk;
        if (pe > P) pe = P;
        const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);

        uint32_t c = 0u;
        for (; c + 64u <= p->C; c += 64u) {
            HVX_Vector vw[9];
            __fp16 wbuf[64] __attribute__((aligned(128)));
            for (uint32_t k = 0u; k < 9u; ++k) {
                for (uint32_t ci = 0u; ci < 64u; ++ci) wbuf[ci] = p->wt[(size_t)(c + ci) * 9u + k];
                vw[k] = *(const HVX_Vector *)wbuf;
            }
            HVX_Vector vb = p->bias ? hvx_loadu_masked_f16(p->bias + c, 64u) : Q6_V_vzero();
            HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vb, v1);
            HVX_Vector be = Q6_V_lo_W(bp), bo = Q6_V_hi_W(bp);

            for (uint32_t gp = ps; gp < pe; ++gp) {
                const uint32_t nb = gp / HW_out;
                const uint32_t rem = gp % HW_out;
                const uint32_t oh = rem / p->W_out;
                const uint32_t ow = rem % p->W_out;
                const __fp16 *in_b = p->in + (size_t)nb * HW_in * p->C;
                __fp16 *out_px = p->out + (size_t)gp * p->C + c;

                HVX_Vector ae = p->bias ? be : Q6_V_vzero();
                HVX_Vector ao = p->bias ? bo : Q6_V_vzero();
                for (uint32_t kh = 0u; kh < 3u; ++kh) {
                    const int32_t ih = (int32_t)(oh * p->stride + kh) - (int32_t)p->pad;
                    if (ih < 0 || (uint32_t)ih >= p->H) continue;
                    const __fp16 *ir = in_b + (size_t)ih * p->W * p->C + c;
                    for (uint32_t kw = 0u; kw < 3u; ++kw) {
                        const int32_t iw = (int32_t)(ow * p->stride + kw) - (int32_t)p->pad;
                        if (iw >= 0 && (uint32_t)iw < p->W) {
                            HVX_Vector vi = hvx_loadu_masked_f16(ir + (size_t)(uint32_t)iw * p->C, 64u);
                            HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vi, vw[kh * 3u + kw]);
                            ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(pr));
                            ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(pr));
                        }
                    }
                }
                HVX_Vector res = qf32_even_odd_to_f16(ae, ao);
                res = hmx_vec_add_bias_act_f16(res, Q6_V_vzero(), 0u, p->act);
                hvx_storeu_f16_unaligned(out_px, res);
            }
        }
        if (c < p->C) {
            for (uint32_t gp = ps; gp < pe; ++gp) {
                const uint32_t nb = gp / HW_out;
                const uint32_t rem = gp % HW_out;
                const uint32_t oh = rem / p->W_out;
                const uint32_t ow = rem % p->W_out;
                const __fp16 *in_b = p->in + (size_t)nb * HW_in * p->C;
                __fp16 *out_px = p->out + (size_t)gp * p->C;
                for (uint32_t ci = c; ci < p->C; ++ci) {
                    float acc = p->bias ? (float)p->bias[ci] : 0.0f;
                    const __fp16 *wc = p->wt + (size_t)ci * 9u;
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t ih = (int32_t)(oh * p->stride + kh) - (int32_t)p->pad;
                        if (ih < 0 || (uint32_t)ih >= p->H) continue;
                        for (uint32_t kw = 0u; kw < 3u; ++kw) {
                            const int32_t iw = (int32_t)(ow * p->stride + kw) - (int32_t)p->pad;
                            if (iw >= 0 && (uint32_t)iw < p->W)
                                acc += (float)in_b[((size_t)ih * p->W + (uint32_t)iw) * p->C + ci] * (float)wc[kh * 3u + kw];
                        }
                    }
                    out_px[ci] = (__fp16)x1e_apply_act(acc, p->act);
                }
            }
        }
}

/* Width 16/32: one vector spans four/two complete rows of one channel.
 * Mask the horizontal seams before accumulation, including the two seams
 * in the vertically shifted vectors. No load crosses a channel boundary. */
static __attribute__((noinline)) void dwconv3_narrow_worker(
    uint32_t tid, uint32_t nt, const dwconv3_v2_ctx_t *p) {
    const uint32_t plane = p->H * p->W;
    const uint32_t row_bytes = 2u * p->W;
    const HVX_Vector zero = Q6_V_vzero();
    const HVX_Vector one = Q6_V_vsplat_R(0x3c003c00u);
    HVX_Vector starts = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2), one, zero);
    if (p->W == 16u) starts = Q6_V_vor_VV(starts, Q6_V_vlalign_VVR(starts, zero, 32));
    starts = Q6_V_vor_VV(starts, Q6_V_vlalign_VVR(starts, zero, 64));
    const HVX_VectorPred has_left = Q6_Q_vcmp_eq_VhVh(starts, zero);
    const HVX_VectorPred has_right = Q6_Q_vcmp_eq_VhVh(Q6_V_vror_VR(starts, 2), zero);
    const uint32_t channels = p->N_batch * p->C;
    const uint32_t block = (channels + nt - 1u) / nt;
    for (uint32_t ch = tid * block; ch < channels && ch < (tid + 1u) * block; ++ch) {
        const __fp16 *src = p->in + (size_t)ch * plane;
        __fp16 *dst = p->out + (size_t)ch * plane;
        const uint32_t ci = ch % p->C;
        HVX_Vector weights[9];
        for (unsigned k = 0; k < 9; ++k) {
            uint16_t bits;
            __builtin_memcpy(&bits, p->wt + ci * 9u + k, 2);
            weights[k] = Q6_V_vsplat_R(bits * 0x10001u);
        }
        uint16_t bias = 0;
        if (p->bias) __builtin_memcpy(&bias, p->bias + ci, 2);
        const HVX_VectorPair init = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(bias * 0x10001u), one);
        HVX_Vector prev = zero;
        HVX_Vector cur = *(const HVX_UVector *)src;
        for (uint32_t pos = 0; pos < plane; pos += 64u) {
            const HVX_Vector next = pos + 64u < plane ? *(const HVX_UVector *)(src + pos + 64u) : zero;
            const HVX_Vector rows[] = { Q6_V_vlalign_VVR(cur, prev, row_bytes), cur,
                                        Q6_V_valign_VVR(next, cur, row_bytes) };
            HVX_Vector lo = Q6_V_lo_W(init), hi = Q6_V_hi_W(init);
            #pragma clang loop unroll(full)
            for (unsigned r = 0; r < 3; ++r) {
                const HVX_Vector mid = rows[r];
                const HVX_Vector taps[] = { Q6_V_vmux_QVV(has_left, Q6_V_vlalign_VVR(mid, zero, 2), zero),
                                            mid, Q6_V_vmux_QVV(has_right, Q6_V_valign_VVR(zero, mid, 2), zero) };
                #pragma clang loop unroll(full)
                for (unsigned x = 0; x < 3; ++x) {
                    HVX_VectorPair prod = Q6_Wqf32_vmpy_VhfVhf(taps[x], weights[3*r+x]);
                    lo = Q6_Vqf32_vadd_Vqf32Vqf32(lo, Q6_V_lo_W(prod));
                    hi = Q6_Vqf32_vadd_Vqf32Vqf32(hi, Q6_V_hi_W(prod));
                }
            }
            HVX_Vector result = qf32_even_odd_to_f16(lo, hi);
            hvx_storeu_f16_unaligned(dst + pos, hmx_vec_add_bias_act_f16(result, zero, 0u, p->act));
            prev = cur;
            cur = next;
        }
    }
}

/* ---- Route-2 single-op tiling: DWConv3 row bands staged in VTCM ----
 * The DDR input plane of one channel is copied band by band (with a 1-2 row halo) into a per-thread VTCM
 * buffer laid out as [row][pitch]: col 0 = left zero, cols 1..W = data, cols W+1.. = zero.
 * Every tap then becomes an unaligned VTCM load, with no edge branches and no scalar DDR loads; while a band is
 * being computed, l2fetch pulls the next band's DDR rows into L2. */
static inline uint32_t dw_stage_pitch(const dwconv3_v2_ctx_t *p) {
    const uint32_t wo64 = (p->W_out + 63u) & ~63u;
    uint32_t need = p->W + 3u;
    const uint32_t rd = (p->stride == 2u) ? (2u * wo64 + 3u) : (wo64 + 3u);
    if (rd > need) need = rd;
    return (need + 63u) & ~63u;
}

/* Output rows per band (0 = does not fit / not applicable) */
static inline uint32_t dw_stage_band_rows(const dwconv3_v2_ctx_t *p, uint32_t nt) {
    if (!p->stage || p->nhwc || p->pad > 1u || (p->stride != 1u && p->stride != 2u) || !p->W_out || !p->H_out) return 0u;
    if (p->stride == 1u && p->W_out <= 64u) return 0u;           /* small maps keep their dedicated paths */
    if (p->N_batch * p->C < nt) return 0u;
    if ((p->W_out - 1u) * p->stride + 2u > p->W + p->pad + 1u) return 0u; /* taps past col W+1 are not zeroed */
    const uint32_t per = (p->stage_bytes / nt) & ~127u;
    const uint32_t row_b = dw_stage_pitch(p) * 2u;
    if (per < 512u + 3u * row_b) return 0u;
    const uint32_t rin = (per - 512u) / row_b;
    uint32_t rb = (rin - 3u) / p->stride + 1u;
    if (rb > p->H_out) rb = p->H_out;
    return rb;
}

/* One 64-wide output strip of a staged DW3 row: b points at staged row kh=0, column of tap kw=0 */
static inline __attribute__((always_inline)) HVX_Vector dw_strip_s1(const __fp16 *b, uint32_t pitch, const HVX_Vector *vw,
                                                                    HVX_Vector ae, HVX_Vector ao) {
#pragma clang loop unroll(full)
    for (uint32_t kh = 0u; kh < 3u; ++kh) {
        const __fp16 *q = b + (size_t)kh * pitch;
        HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(*(const HVX_UVector *)(q), vw[kh * 3u + 0u]);
        HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(*(const HVX_UVector *)(q + 1u), vw[kh * 3u + 1u]);
        HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(*(const HVX_UVector *)(q + 2u), vw[kh * 3u + 2u]);
        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p0)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p0));
        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p1)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p1));
        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p2)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p2));
    }
    return qf32_even_odd_to_f16(ae, ao);
}
static inline __attribute__((always_inline)) HVX_Vector dw_strip_s2(const __fp16 *b, uint32_t pitch, const HVX_Vector *vw,
                                                                    HVX_Vector ae, HVX_Vector ao) {
#pragma clang loop unroll(full)
    for (uint32_t kh = 0u; kh < 3u; ++kh) {
        const __fp16 *q = b + (size_t)kh * pitch;
        HVX_VectorPair d0 = Q6_W_vdeal_VVR(*(const HVX_UVector *)(q + 64u), *(const HVX_UVector *)(q), -2);
        HVX_VectorPair d1 = Q6_W_vdeal_VVR(*(const HVX_UVector *)(q + 66u), *(const HVX_UVector *)(q + 2u), -2);
        HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_lo_W(d0), vw[kh * 3u + 0u]);
        HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_hi_W(d0), vw[kh * 3u + 1u]);
        HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_lo_W(d1), vw[kh * 3u + 2u]);
        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p0)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p0));
        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p1)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p1));
        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p2)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p2));
    }
    return qf32_even_odd_to_f16(ae, ao);
}

static __attribute__((noinline)) void dwconv3_staged_worker(uint32_t tid, uint32_t nt, const dwconv3_v2_ctx_t *p,
                                                           uint32_t rb) {
    const uint32_t total_ch = p->N_batch * p->C;
    const uint32_t c_chunk = (total_ch + nt - 1u) / nt;
    const uint32_t ch0 = tid * c_chunk;
    const uint32_t ch1 = (ch0 + c_chunk < total_ch) ? (ch0 + c_chunk) : total_ch;
    if (ch0 >= ch1) return;
    const uint32_t W = p->W, H = p->H, Wo = p->W_out, s = p->stride, pad = p->pad;
    const uint32_t oh_a = p->oh_a, oh_b = p->oh_b ? p->oh_b : p->H_out;
    const int32_t row_base = p->row_base;
    const uint32_t pitch = dw_stage_pitch(p);
    const uint32_t per = (p->stage_bytes / nt) & ~127u;
    __fp16 *stg = (__fp16 *)(p->stage + (size_t)tid * per);
    const HVX_Vector vzero = Q6_V_vzero();
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const size_t in_cs = p->in_ch_stride ? p->in_ch_stride : (size_t)H * W;
    const size_t out_cs = p->out_ch_stride ? p->out_ch_stride : (size_t)p->H_out * Wo;

    for (uint32_t ch = ch0; ch < ch1; ++ch) {
        const __fp16 *in_c = p->in + (size_t)ch * in_cs;
        const __fp16 *w_c = p->wt + (size_t)(ch % p->C) * 9u;
        __fp16 *out_c = p->out + (size_t)ch * out_cs;
        HVX_Vector vw[9];
        for (uint32_t k = 0u; k < 9u; ++k) {
            uint16_t wu;
            __builtin_memcpy(&wu, &w_c[k], 2u);
            vw[k] = Q6_V_vsplat_R(((uint32_t)wu << 16) | wu);
        }
        HVX_Vector b_lo = vzero, b_hi = vzero;
        if (p->bias) {
            const uint16_t b_u16 = ((const uint16_t *)p->bias)[ch % p->C];
            HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(Q6_V_vsplat_R(((uint32_t)b_u16 << 16) | b_u16), v1);
            b_lo = Q6_V_lo_W(bp); b_hi = Q6_V_hi_W(bp);
        }
        for (uint32_t oh0 = oh_a; oh0 < oh_b; oh0 += rb) {
            const uint32_t nb = (oh_b - oh0 < rb) ? (oh_b - oh0) : rb;
            const int32_t ih0 = (int32_t)(oh0 * s) - (int32_t)pad;
            const uint32_t rin = (nb - 1u) * s + 3u;
            /* prefetch the next band (or the next channel's first band) into L2 */
            if (!p->no_pf) {
                const __fp16 *pf_c = in_c;
                int32_t pf0 = ih0 + (int32_t)(rb * s);
                if (oh0 + rb >= oh_b) { pf_c = (ch + 1u < ch1) ? in_c + in_cs : NULL; pf0 = (int32_t)(oh_a * s) - (int32_t)pad; }
                if (pf_c) {
                    if (pf0 < 0) pf0 = 0;
                    if ((uint32_t)pf0 < H) {
                        uint32_t pfn = rb * s + 3u;
                        if ((uint32_t)pf0 + pfn > H) pfn = H - (uint32_t)pf0;
                        x1e_l2fetch_linear(pf_c + (ptrdiff_t)(pf0 - row_base) * W, (size_t)pfn * W * 2u);
                    }
                }
            }
            /* stage rows ih0 .. ih0+rin-1 */
            for (uint32_t r = 0u; r < rin; ++r) {
                const int32_t ih = ih0 + (int32_t)r;
                __fp16 *srow = stg + (size_t)r * pitch;
                if (ih < 0 || (uint32_t)ih >= H) {
                    for (uint32_t j = 0u; j < pitch; j += 64u) *(HVX_Vector *)(srow + j) = vzero;
                    continue;
                }
                const __fp16 *irow = in_c + (ptrdiff_t)(ih - row_base) * W;
                for (uint32_t j = 0u; j < W; j += 64u) {
                    const uint32_t n = (W - j < 64u) ? (W - j) : 64u;
                    *(HVX_UVector *)(srow + 1u + j) = x1e_ld_span_f16(irow + j, n);
                }
                for (uint32_t j = W + 1u; j < pitch; j += 64u) *(HVX_UVector *)(srow + j) = vzero;
                ((uint16_t *)srow)[0] = 0u;
            }
            /* compute output rows oh0 .. oh0+nb-1, two rows per step: 4 independent qf32 accumulator chains
             * (the per-row add order is unchanged, so results are bit-identical to the one-row loop) */
            const uint32_t act = p->act;
            uint32_t r = 0u;
            for (; r + 3u < nb; r += 4u) {
                __fp16 *o0 = out_c + (size_t)(oh0 + r - oh_a) * Wo;
                const __fp16 *q0 = stg + (size_t)(r * s) * pitch;
                const size_t rs = (size_t)s * pitch;
                for (uint32_t ow0 = 0u; ow0 < Wo; ow0 += 64u) {
                    const uint32_t step = (Wo - ow0 < 64u) ? (Wo - ow0) : 64u;
                    HVX_Vector v0, v1, v2, v3;
                    if (s == 1u) {
                        const __fp16 *b = q0 + ow0 + 1u - pad;
                        v0 = dw_strip_s1(b, pitch, vw, b_lo, b_hi);
                        v1 = dw_strip_s1(b + rs, pitch, vw, b_lo, b_hi);
                        v2 = dw_strip_s1(b + 2u * rs, pitch, vw, b_lo, b_hi);
                        v3 = dw_strip_s1(b + 3u * rs, pitch, vw, b_lo, b_hi);
                    } else {
                        const __fp16 *b = q0 + 2u * ow0 + 1u - pad;
                        v0 = dw_strip_s2(b, pitch, vw, b_lo, b_hi);
                        v1 = dw_strip_s2(b + rs, pitch, vw, b_lo, b_hi);
                        v2 = dw_strip_s2(b + 2u * rs, pitch, vw, b_lo, b_hi);
                        v3 = dw_strip_s2(b + 3u * rs, pitch, vw, b_lo, b_hi);
                    }
                    if (act != X1E_NPU_ACT_NONE) {
                        v0 = hmx_vec_add_bias_act_f16_n(v0, vzero, 0u, act, step);
                        v1 = hmx_vec_add_bias_act_f16_n(v1, vzero, 0u, act, step);
                        v2 = hmx_vec_add_bias_act_f16_n(v2, vzero, 0u, act, step);
                        v3 = hmx_vec_add_bias_act_f16_n(v3, vzero, 0u, act, step);
                    }
                    __fp16 *d = o0 + ow0;
                    if (step == 64u) {
                        hvx_storeu_f16_unaligned(d, v0); hvx_storeu_f16_unaligned(d + Wo, v1);
                        hvx_storeu_f16_unaligned(d + 2u * Wo, v2); hvx_storeu_f16_unaligned(d + 3u * Wo, v3);
                    } else {
                        x1e_vstoreu_bytes(d, v0, 2u * step); x1e_vstoreu_bytes(d + Wo, v1, 2u * step);
                        x1e_vstoreu_bytes(d + 2u * Wo, v2, 2u * step); x1e_vstoreu_bytes(d + 3u * Wo, v3, 2u * step);
                    }
                }
            }
            for (; r + 1u < nb; r += 2u) {
                __fp16 *orow0 = out_c + (size_t)(oh0 + r - oh_a) * Wo;
                __fp16 *orow1 = orow0 + Wo;
                const __fp16 *s0 = stg + (size_t)(r * s) * pitch;
                const __fp16 *s1r = stg + (size_t)((r + 1u) * s) * pitch;
                for (uint32_t ow0 = 0u; ow0 < Wo; ow0 += 64u) {
                    const uint32_t step = (Wo - ow0 < 64u) ? (Wo - ow0) : 64u;
                    HVX_Vector res0, res1;
                    if (s == 1u) {
                        const uint32_t c = ow0 + 1u - pad;
                        res0 = dw_strip_s1(s0 + c, pitch, vw, b_lo, b_hi);
                        res1 = dw_strip_s1(s1r + c, pitch, vw, b_lo, b_hi);
                    } else {
                        const uint32_t c = 2u * ow0 + 1u - pad;
                        res0 = dw_strip_s2(s0 + c, pitch, vw, b_lo, b_hi);
                        res1 = dw_strip_s2(s1r + c, pitch, vw, b_lo, b_hi);
                    }
                    if (act != X1E_NPU_ACT_NONE) {
                        res0 = hmx_vec_add_bias_act_f16_n(res0, vzero, 0u, act, step);
                        res1 = hmx_vec_add_bias_act_f16_n(res1, vzero, 0u, act, step);
                    }
                    if (step == 64u) { hvx_storeu_f16_unaligned(orow0 + ow0, res0); hvx_storeu_f16_unaligned(orow1 + ow0, res1); }
                    else { x1e_vstoreu_bytes(orow0 + ow0, res0, 2u * step); x1e_vstoreu_bytes(orow1 + ow0, res1, 2u * step); }
                }
            }
            if (r < nb) {
                __fp16 *orow = out_c + (size_t)(oh0 + r - oh_a) * Wo;
                const __fp16 *s0 = stg + (size_t)(r * s) * pitch;
                for (uint32_t ow0 = 0u; ow0 < Wo; ow0 += 64u) {
                    const uint32_t step = (Wo - ow0 < 64u) ? (Wo - ow0) : 64u;
                    HVX_Vector res = (s == 1u) ? dw_strip_s1(s0 + ow0 + 1u - pad, pitch, vw, b_lo, b_hi)
                                               : dw_strip_s2(s0 + 2u * ow0 + 1u - pad, pitch, vw, b_lo, b_hi);
                    if (act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16_n(res, vzero, 0u, act, step);
                    if (step == 64u) hvx_storeu_f16_unaligned(orow + ow0, res);
                    else x1e_vstoreu_bytes(orow + ow0, res, 2u * step);
                }
            }
        }
    }
}

static void dwconv3_window_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const dwconv3_v2_ctx_t *p = (const dwconv3_v2_ctx_t *)vctx;
    dwconv3_staged_worker(tid, nt, p, p->band_rows);
}

static void dwconv3_v2_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const dwconv3_v2_ctx_t *p = (const dwconv3_v2_ctx_t *)vctx;
    const uint32_t HW_in = p->H * p->W;
    const uint32_t HW_out = p->H_out * p->W_out;

    if (p->nhwc) {
        dwconv3_v2_nhwc_worker(tid, nt, p, HW_in, HW_out);
        return;
    }

    {
        const uint32_t rb = dw_stage_band_rows(p, nt);
        if (rb) { dwconv3_staged_worker(tid, nt, p, rb); return; }
    }

    if (p->stride == 1u && p->pad == 1u && p->H == p->H_out && p->W == p->W_out &&
        (p->W == 16u || p->W == 32u) && HW_in && !(HW_in & 63u)) {
        dwconv3_narrow_worker(tid, nt, p);
        return;
    }

    /* Fast per-channel row-sliding path for NCHW stride=1, pad=1, W==W_out<=64 (1 load/row, weights loaded once) */
    if (p->stride == 1u && p->pad == 1u && p->W == p->W_out && p->W_out >= 1u && p->W_out <= 64u &&
        (p->N_batch * p->C) >= 4u) {
        const uint32_t total_ch = p->N_batch * p->C;
        const uint32_t c_chunk = (total_ch + nt - 1u) / nt;
        const uint32_t ch0 = tid * c_chunk;
        const uint32_t ch1 = (ch0 + c_chunk < total_ch) ? (ch0 + c_chunk) : total_ch;
        const uint32_t W = p->W, H = p->H;
        const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
        const HVX_Vector vzero = Q6_V_vzero();
        const HVX_VectorPred qw = Q6_Q_vsetq_R(2u * W);

        for (uint32_t ch = ch0; ch < ch1; ++ch) {
            const __fp16 *in_c = p->in + (size_t)ch * HW_in;
            const __fp16 *w_c = p->wt + (size_t)(ch % p->C) * 9u;
            __fp16 *out_c = p->out + (size_t)ch * HW_out;
            HVX_Vector vw[9];
            for (uint32_t k = 0u; k < 9u; ++k) {
                uint16_t wu;
                __builtin_memcpy(&wu, &w_c[k], 2u);
                vw[k] = Q6_V_vsplat_R(((uint32_t)wu << 16) | wu);
            }
            HVX_Vector b_lo = vzero, b_hi = vzero;
            if (p->bias) {
                const uint16_t b_u16 = ((const uint16_t *)p->bias)[ch % p->C];
                const HVX_Vector vb = Q6_V_vsplat_R(((uint32_t)b_u16 << 16) | b_u16);
                HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vb, v1);
                b_lo = Q6_V_lo_W(bp);
                b_hi = Q6_V_hi_W(bp);
            }

            /* two output rows per step over a rolling 4-row window (rows oh-1 .. oh+2): 4 independent qf32
             * accumulator chains; per-row add order unchanged, so results are bit-identical to the 1-row loop */
#define X1E_DW_LDROW(i, L_, M_, R_) do { M_ = x1e_ld_span_f16(in_c + (size_t)(i) * W, W); \
            if (W < 64u) M_ = Q6_V_vmux_QVV(qw, M_, vzero); \
            L_ = Q6_V_vlalign_VVR(M_, vzero, 2u); R_ = Q6_V_valign_VVR(vzero, M_, 2u); } while (0)
#define X1E_DW_ACC3(LO, HI, L_, M_, R_, k) do { \
            HVX_VectorPair q0_ = Q6_Wqf32_vmpy_VhfVhf(L_, vw[(k)]); \
            HVX_VectorPair q1_ = Q6_Wqf32_vmpy_VhfVhf(M_, vw[(k) + 1u]); \
            HVX_VectorPair q2_ = Q6_Wqf32_vmpy_VhfVhf(R_, vw[(k) + 2u]); \
            LO = Q6_Vqf32_vadd_Vqf32Vqf32(LO, Q6_V_lo_W(q0_)); HI = Q6_Vqf32_vadd_Vqf32Vqf32(HI, Q6_V_hi_W(q0_)); \
            LO = Q6_Vqf32_vadd_Vqf32Vqf32(LO, Q6_V_lo_W(q1_)); HI = Q6_Vqf32_vadd_Vqf32Vqf32(HI, Q6_V_hi_W(q1_)); \
            LO = Q6_Vqf32_vadd_Vqf32Vqf32(LO, Q6_V_lo_W(q2_)); HI = Q6_Vqf32_vadd_Vqf32Vqf32(HI, Q6_V_hi_W(q2_)); } while (0)
#define X1E_DW_STROW(oh_, RES) do { HVX_Vector r_ = (RES); \
            if (p->act != X1E_NPU_ACT_NONE) r_ = hmx_vec_add_bias_act_f16_n(r_, vzero, 0u, p->act, W); \
            __fp16 *dst_ = out_c + (size_t)(oh_) * W; \
            if (W == 64u) hvx_storeu_f16_unaligned(dst_, r_); else x1e_vstoreu_bytes(dst_, r_, 2u * W); } while (0)
            HVX_Vector lA = vzero, mA = vzero, rA = vzero, lB, mB, rB, lC, mC, rC, lD, mD, rD;
            X1E_DW_LDROW(0u, lB, mB, rB);
            uint32_t oh = 0u;
            for (; oh + 1u < H; oh += 2u) {
                X1E_DW_LDROW(oh + 1u, lC, mC, rC);
                const int hasD = (oh + 2u < H);
                lD = mD = rD = vzero;
                if (hasD) X1E_DW_LDROW(oh + 2u, lD, mD, rD);
                HVX_Vector a0lo = b_lo, a0hi = b_hi, a1lo = b_lo, a1hi = b_hi;
                if (oh > 0u) X1E_DW_ACC3(a0lo, a0hi, lA, mA, rA, 0u);
                X1E_DW_ACC3(a1lo, a1hi, lB, mB, rB, 0u);
                X1E_DW_ACC3(a0lo, a0hi, lB, mB, rB, 3u);
                X1E_DW_ACC3(a1lo, a1hi, lC, mC, rC, 3u);
                X1E_DW_ACC3(a0lo, a0hi, lC, mC, rC, 6u);
                if (hasD) X1E_DW_ACC3(a1lo, a1hi, lD, mD, rD, 6u);
                X1E_DW_STROW(oh, qf32_even_odd_to_f16(a0lo, a0hi));
                X1E_DW_STROW(oh + 1u, qf32_even_odd_to_f16(a1lo, a1hi));
                lA = lC; mA = mC; rA = rC;
                lB = lD; mB = mD; rB = rD;
            }
            if (oh < H) { /* odd H: last row, no row below */
                HVX_Vector alo = b_lo, ahi = b_hi;
                if (oh > 0u) X1E_DW_ACC3(alo, ahi, lA, mA, rA, 0u);
                X1E_DW_ACC3(alo, ahi, lB, mB, rB, 3u);
                X1E_DW_STROW(oh, qf32_even_odd_to_f16(alo, ahi));
            }
#undef X1E_DW_LDROW
#undef X1E_DW_ACC3
#undef X1E_DW_STROW
        }
        return;
    }

    /* Fast per-channel path for NCHW stride=2, pad=0/1 (weights loaded once, zero divisions) */
    if (p->stride == 2u && p->pad <= 1u && p->W_out >= 1u && (2u * p->W_out) <= p->W + 1u &&
        (p->N_batch * p->C) >= 4u) {
        const uint32_t total_ch = p->N_batch * p->C;
        const uint32_t c_chunk = (total_ch + nt - 1u) / nt;
        const uint32_t ch0 = tid * c_chunk;
        const uint32_t ch1 = (ch0 + c_chunk < total_ch) ? (ch0 + c_chunk) : total_ch;
        const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
        const HVX_Vector vzero = Q6_V_vzero();

        for (uint32_t ch = ch0; ch < ch1; ++ch) {
            const __fp16 *in_c = p->in + (size_t)ch * HW_in;
            const __fp16 *w_c = p->wt + (size_t)(ch % p->C) * 9u;
            __fp16 *out_c = p->out + (size_t)ch * HW_out;
            HVX_Vector vw[9];
            for (uint32_t k = 0u; k < 9u; ++k) {
                uint16_t wu;
                __builtin_memcpy(&wu, &w_c[k], 2u);
                vw[k] = Q6_V_vsplat_R(((uint32_t)wu << 16) | wu);
            }
            HVX_Vector b_lo = vzero, b_hi = vzero;
            if (p->bias) {
                const uint16_t b_u16 = ((const uint16_t *)p->bias)[ch % p->C];
                const HVX_Vector vb = Q6_V_vsplat_R(((uint32_t)b_u16 << 16) | b_u16);
                HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vb, v1);
                b_lo = Q6_V_lo_W(bp);
                b_hi = Q6_V_hi_W(bp);
            }
            for (uint32_t oh = 0u; oh < p->H_out; ++oh) {
                __fp16 *out_row = out_c + (size_t)oh * p->W_out;
                const uint32_t kh_s = (oh == 0u && p->pad == 1u) ? 1u : 0u;
                for (uint32_t ow0 = 0u; ow0 < p->W_out; ow0 += 64u) {
                    const uint32_t step = (p->W_out - ow0 < 64u) ? (p->W_out - ow0) : 64u;
                    const uint32_t in_base = ow0 * 2u;
                    HVX_Vector ae = b_lo, ao = b_hi;
                    for (uint32_t kh = kh_s; kh < 3u; ++kh) {
                        const uint32_t ih = oh * 2u + kh - p->pad;
                        if (ih >= p->H) break;
                        const __fp16 *ir = in_c + (size_t)ih * p->W;
                        const uint32_t rem_in = (in_base < p->W) ? (p->W - in_base) : 0u;
                        HVX_Vector v0 = (rem_in > 0u) ? x1e_ld_span_f16(ir + in_base, rem_in < 64u ? rem_in : 64u) : vzero;
                        HVX_Vector v1_in = (rem_in > 64u) ? x1e_ld_span_f16(ir + in_base + 64u, (rem_in - 64u) < 64u ? (rem_in - 64u) : 64u) : vzero;
                        if (rem_in < 64u) v0 = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * rem_in), v0, vzero);
                        else if (rem_in < 128u) v1_in = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * (rem_in - 64u)), v1_in, vzero);
                        HVX_VectorPair vd = Q6_W_vdeal_VVR(v1_in, v0, -2);
                        HVX_Vector vm = Q6_V_lo_W(vd);
                        HVX_Vector vr = Q6_V_hi_W(vd);
                        /* pad=1: taps in[2ow-1, 2ow, 2ow+1]; pad=0 (TF_SAME bottom/right pad split into a PAD op): in[2ow, 2ow+1, 2ow+2] */
                        HVX_Vector vl;
                        if (p->pad == 1u) {
                            uint16_t left_scalar = (in_base > 0u) ? *(const uint16_t *)(ir + in_base - 1u) : 0u;
                            HVX_Vector vleft_fill = Q6_V_vsplat_R(((uint32_t)left_scalar << 16) | left_scalar);
                            vl = Q6_V_vlalign_VVR(vr, vleft_fill, 2u);
                        } else {
                            uint16_t right_scalar = (in_base + 128u < p->W) ? *(const uint16_t *)(ir + in_base + 128u) : 0u;
                            HVX_Vector vright_fill = Q6_V_vsplat_R(((uint32_t)right_scalar << 16) | right_scalar);
                            vl = vm;                                  /* tap 0: in[2ow]   */
                            vm = vr;                                  /* tap 1: in[2ow+1] */
                            vr = Q6_V_valign_VVR(vright_fill, vl, 2u); /* tap 2: in[2ow+2] */
                        }
                        HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vl, vw[kh * 3u + 0u]);
                        HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vm, vw[kh * 3u + 1u]);
                        HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vr, vw[kh * 3u + 2u]);
                        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p0)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p0));
                        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p1)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p1));
                        ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p2)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p2));
                    }
                    HVX_Vector res = qf32_even_odd_to_f16(ae, ao);
                    if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16_n(res, vzero, 0u, p->act, step);
                    if (step == 64u) hvx_storeu_f16_unaligned(out_row + ow0, res);
                    else x1e_vstoreu_bytes(out_row + ow0, res, 2u * step);
                }
            }
        }
        return;
    }

    /* NCHW: parallelize across (N_batch * C * H_out) and vectorize ANY W_out >= 16 */
    const uint32_t total_rows = p->N_batch * p->C * p->H_out;
    const uint32_t chunk = (total_rows + nt - 1u) / nt;
    const uint32_t rs = tid * chunk;
    uint32_t re = rs + chunk;
    if (re > total_rows) re = total_rows;
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);

    const uint32_t CH = p->C * p->H_out;
    uint32_t nb = (CH > 0u) ? (rs / CH) : 0u;
    uint32_t rem = (CH > 0u) ? (rs % CH) : 0u;
    uint32_t c = (p->H_out > 0u) ? (rem / p->H_out) : 0u;
    uint32_t oh = (p->H_out > 0u) ? (rem % p->H_out) : 0u;

    for (uint32_t idx = rs; idx < re; ) {
        uint32_t adv = 1u;
        const __fp16 *in_c = p->in + ((size_t)nb * p->C + c) * HW_in;
        const __fp16 *w_c = p->wt + (size_t)c * 9u;
        __fp16 *out_row = p->out + (((size_t)nb * p->C + c) * p->H_out + oh) * p->W_out;
        const uint16_t b_u16 = p->bias ? ((const uint16_t *)p->bias)[c] : 0u;
        const float bval = p->bias ? x1e_h2f(b_u16) : 0.0f;
        const HVX_Vector vbias = p->bias ? Q6_V_vsplat_R(((uint32_t)b_u16 << 16) | b_u16) : Q6_V_vzero();

        if (p->stride == 2u && p->pad <= 1u && p->W_out >= 1u && (2u * p->W_out) <= p->W + 1u) {
            const HVX_Vector vzero = Q6_V_vzero();
            for (uint32_t ow0 = 0u; ow0 < p->W_out; ow0 += 64u) {
                const uint32_t step = (p->W_out - ow0 < 64u) ? (p->W_out - ow0) : 64u;
                const uint32_t in_base = ow0 * 2u;
                HVX_Vector ae = vzero, ao = vzero;
                if (p->bias) {
                    HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vbias, v1);
                    ae = Q6_V_lo_W(bp); ao = Q6_V_hi_W(bp);
                }
                const uint32_t kh_s = (oh == 0u && p->pad == 1u) ? 1u : 0u;
                for (uint32_t kh = kh_s; kh < 3u; ++kh) {
                    const uint32_t ih = oh * 2u + kh - p->pad;
                    if (ih >= p->H) break;
                    const __fp16 *ir = in_c + (size_t)ih * p->W;
                    const uint32_t rem_in = (in_base < p->W) ? (p->W - in_base) : 0u;
                    HVX_Vector v0 = (rem_in > 0u) ? x1e_ld_span_f16(ir + in_base, rem_in < 64u ? rem_in : 64u) : vzero;
                    HVX_Vector v1_in = (rem_in > 64u) ? x1e_ld_span_f16(ir + in_base + 64u, (rem_in - 64u) < 64u ? (rem_in - 64u) : 64u) : vzero;
                    if (rem_in < 64u) v0 = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * rem_in), v0, vzero);
                    else if (rem_in < 128u) v1_in = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * (rem_in - 64u)), v1_in, vzero);
                    HVX_VectorPair vd = Q6_W_vdeal_VVR(v1_in, v0, -2);
                    HVX_Vector vm = Q6_V_lo_W(vd); /* in[2*ow0 + 0, 2, 4, ...] */
                    HVX_Vector vr = Q6_V_hi_W(vd); /* in[2*ow0 + 1, 3, 5, ...] */
                    /* pad=1: taps in[2ow-1, 2ow, 2ow+1]; pad=0 (TF_SAME bottom/right pad split into a PAD op): in[2ow, 2ow+1, 2ow+2] */
                    HVX_Vector vl;
                    if (p->pad == 1u) {
                        uint16_t left_scalar = (in_base > 0u) ? *(const uint16_t *)(ir + in_base - 1u) : 0u;
                        HVX_Vector vleft_fill = Q6_V_vsplat_R(((uint32_t)left_scalar << 16) | left_scalar);
                        vl = Q6_V_vlalign_VVR(vr, vleft_fill, 2u);
                    } else {
                        uint16_t right_scalar = (in_base + 128u < p->W) ? *(const uint16_t *)(ir + in_base + 128u) : 0u;
                        HVX_Vector vright_fill = Q6_V_vsplat_R(((uint32_t)right_scalar << 16) | right_scalar);
                        vl = vm;                                  /* tap 0: in[2ow]   */
                        vm = vr;                                  /* tap 1: in[2ow+1] */
                        vr = Q6_V_valign_VVR(vright_fill, vl, 2u); /* tap 2: in[2ow+2] */
                    }
                    uint16_t wu0, wu1, wu2;
                    __builtin_memcpy(&wu0, &w_c[kh * 3u + 0u], 2u);
                    __builtin_memcpy(&wu1, &w_c[kh * 3u + 1u], 2u);
                    __builtin_memcpy(&wu2, &w_c[kh * 3u + 2u], 2u);
                    HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vl, Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0));
                    HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vm, Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1));
                    HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vr, Q6_V_vsplat_R(((uint32_t)wu2 << 16) | wu2));
                    ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p0)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p0));
                    ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p1)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p1));
                    ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p2)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p2));
                }
                HVX_Vector res = qf32_even_odd_to_f16(ae, ao);
                if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16(res, vzero, 0u, p->act);
                if (step == 64u) hvx_storeu_f16_unaligned(out_row + ow0, res);
                else x1e_vstoreu_bytes(out_row + ow0, res, 2u * step);
            }
        } else if (p->stride == 1u && p->pad == 1u && p->W == p->W_out && p->W_out >= 8u && p->W_out <= 32u &&
            (p->act == X1E_NPU_ACT_SILU || p->act == X1E_NPU_ACT_SIGMOID) &&
            (oh + 1u < p->H_out) && (idx + 1u < re)) {
            const uint32_t W = p->W;
            const HVX_Vector vzero = Q6_V_vzero();
            const HVX_VectorPred qw = Q6_Q_vsetq_R(2u * W);
            HVX_Vector alo0 = vzero, ahi0 = vzero, alo1 = vzero, ahi1 = vzero;
            if (p->bias) {
                HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vbias, v1);
                alo0 = alo1 = Q6_V_lo_W(bp);
                ahi0 = ahi1 = Q6_V_hi_W(bp);
            }
            for (uint32_t kh = 0u; kh < 3u; ++kh) {
                const int32_t ih0 = (int32_t)(oh + kh) - 1;
                const int32_t ih1 = ih0 + 1;
                uint16_t wu0, wu1, wu2;
                __builtin_memcpy(&wu0, &w_c[kh * 3u + 0u], 2u);
                __builtin_memcpy(&wu1, &w_c[kh * 3u + 1u], 2u);
                __builtin_memcpy(&wu2, &w_c[kh * 3u + 2u], 2u);
                const HVX_Vector vw0 = Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0);
                const HVX_Vector vw1 = Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1);
                const HVX_Vector vw2 = Q6_V_vsplat_R(((uint32_t)wu2 << 16) | wu2);
                if (ih0 >= 0 && (uint32_t)ih0 < p->H) {
                    HVX_Vector vm = x1e_ld_span_f16(in_c + (size_t)ih0 * W, W);
                    vm = Q6_V_vmux_QVV(qw, vm, vzero);
                    HVX_Vector vl = Q6_V_vlalign_VVR(vm, vzero, 2u);
                    HVX_Vector vr = Q6_V_valign_VVR(vzero, vm, 2u);
                    HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vl, vw0);
                    HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vm, vw1);
                    HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vr, vw2);
                    alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p0)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p0));
                    alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p1)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p1));
                    alo0 = Q6_Vqf32_vadd_Vqf32Vqf32(alo0, Q6_V_lo_W(p2)); ahi0 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi0, Q6_V_hi_W(p2));
                }
                if (ih1 >= 0 && (uint32_t)ih1 < p->H) {
                    HVX_Vector vm = x1e_ld_span_f16(in_c + (size_t)ih1 * W, W);
                    vm = Q6_V_vmux_QVV(qw, vm, vzero);
                    HVX_Vector vl = Q6_V_vlalign_VVR(vm, vzero, 2u);
                    HVX_Vector vr = Q6_V_valign_VVR(vzero, vm, 2u);
                    HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vl, vw0);
                    HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vm, vw1);
                    HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vr, vw2);
                    alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p0)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p0));
                    alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p1)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p1));
                    alo1 = Q6_Vqf32_vadd_Vqf32Vqf32(alo1, Q6_V_lo_W(p2)); ahi1 = Q6_Vqf32_vadd_Vqf32Vqf32(ahi1, Q6_V_hi_W(p2));
                }
            }
            HVX_Vector res0 = qf32_even_odd_to_f16(alo0, ahi0);
            HVX_Vector res1 = qf32_even_odd_to_f16(alo1, ahi1);
            HVX_Vector comb = Q6_V_vmux_QVV(Q6_Q_vsetq_R(64u), res0, Q6_V_vror_VR(res1, 64));
            comb = hmx_vec_add_bias_act_f16(comb, vzero, 0u, p->act);
            x1e_vstoreu_bytes(out_row, comb, 2u * W);
            x1e_vstoreu_bytes(out_row + W, Q6_V_vror_VR(comb, 64), 2u * W);
            adv = 2u;
        } else if (p->stride == 1u && p->pad == 1u && p->W == p->W_out && p->W_out >= 1u && p->W_out <= 64u) {
            const uint32_t W = p->W;
            const HVX_Vector vzero = Q6_V_vzero();
            const HVX_VectorPred qw = Q6_Q_vsetq_R(2u * W);
            HVX_Vector alo = vzero, ahi = vzero;
            if (p->bias) {
                HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vbias, v1);
                alo = Q6_V_lo_W(bp); ahi = Q6_V_hi_W(bp);
            }
            const uint32_t kh_s = (oh == 0u) ? 1u : 0u;
            const uint32_t kh_e = (oh + 1u == p->H) ? 2u : 3u;
            for (uint32_t kh = kh_s; kh < kh_e; ++kh) {
                const uint32_t ih = oh + kh - 1u;
                HVX_Vector vm = x1e_ld_span_f16(in_c + (size_t)ih * W, W);
                if (W < 64u) vm = Q6_V_vmux_QVV(qw, vm, vzero);
                HVX_Vector vl = Q6_V_vlalign_VVR(vm, vzero, 2u);
                HVX_Vector vr = Q6_V_valign_VVR(vzero, vm, 2u);
                uint16_t wu0, wu1, wu2;
                __builtin_memcpy(&wu0, &w_c[kh * 3u + 0u], 2u);
                __builtin_memcpy(&wu1, &w_c[kh * 3u + 1u], 2u);
                __builtin_memcpy(&wu2, &w_c[kh * 3u + 2u], 2u);
                HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vl, Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0));
                HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vm, Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1));
                HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vr, Q6_V_vsplat_R(((uint32_t)wu2 << 16) | wu2));
                alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(p0));
                ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(p0));
                alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(p1));
                ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(p1));
                alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(p2));
                ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(p2));
            }
            HVX_Vector res = qf32_even_odd_to_f16(alo, ahi);
            if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16(res, vzero, 0u, p->act);
            if (W == 64u) hvx_storeu_f16_unaligned(out_row, res);
            else x1e_vstoreu_bytes(out_row, res, 2u * W);
        } else if (p->stride == 1u && p->W_out >= 1u) {
        const HVX_Vector vzero = Q6_V_vzero();
        for (uint32_t ow0 = 0u; ow0 < p->W_out; ow0 += 64u) {
            const uint32_t step = (p->W_out - ow0 < 64u) ? (p->W_out - ow0) : 64u;
            const int32_t base = (int32_t)ow0 + 1 - (int32_t)p->pad;
            const uint32_t avail = (base >= 0 && (uint32_t)base < p->W) ? (p->W - (uint32_t)base) : 0u;
            const uint32_t n_c = (avail < 64u) ? avail : 64u;
            const HVX_VectorPred qn = (n_c < 64u) ? Q6_Q_vsetq_R(2u * n_c) : Q6_Q_vsetq_R(128u);
            HVX_Vector ae = vzero, ao = vzero;
            if (p->bias) {
                HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vbias, v1);
                ae = Q6_V_lo_W(bp); ao = Q6_V_hi_W(bp);
            }
            for (uint32_t kh = 0u; kh < 3u; ++kh) {
                const int32_t ih = (int32_t)(oh + kh) - (int32_t)p->pad;
                if (ih < 0 || (uint32_t)ih >= p->H) continue;
                const __fp16 *ir = in_c + (size_t)ih * p->W;
                HVX_Vector vm = (n_c > 0u) ? x1e_ld_span_f16(ir + base, n_c) : vzero;
                if (n_c < 64u) vm = Q6_V_vmux_QVV(qn, vm, vzero);
                uint16_t l1 = (base >= 1 && (uint32_t)(base - 1) < p->W) ? *(const uint16_t *)(ir + base - 1) : 0u;
                uint16_t r1 = (n_c == 64u && (uint32_t)base + 64u < p->W) ? *(const uint16_t *)(ir + base + 64u) : 0u;
                HVX_Vector vl = Q6_V_vlalign_VVR(vm, Q6_V_vsplat_R(((uint32_t)l1 << 16) | l1), 2u);
                HVX_Vector vr = Q6_V_valign_VVR(Q6_V_vsplat_R(((uint32_t)r1 << 16) | r1), vm, 2u);
                uint16_t wu0, wu1, wu2;
                __builtin_memcpy(&wu0, &w_c[kh * 3u + 0u], 2u);
                __builtin_memcpy(&wu1, &w_c[kh * 3u + 1u], 2u);
                __builtin_memcpy(&wu2, &w_c[kh * 3u + 2u], 2u);
                HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(vl, Q6_V_vsplat_R(((uint32_t)wu0 << 16) | wu0));
                HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(vm, Q6_V_vsplat_R(((uint32_t)wu1 << 16) | wu1));
                HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(vr, Q6_V_vsplat_R(((uint32_t)wu2 << 16) | wu2));
                ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p0)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p0));
                ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p1)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p1));
                ae = Q6_Vqf32_vadd_Vqf32Vqf32(ae, Q6_V_lo_W(p2)); ao = Q6_Vqf32_vadd_Vqf32Vqf32(ao, Q6_V_hi_W(p2));
            }
            HVX_Vector res = qf32_even_odd_to_f16(ae, ao);
            if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16_n(res, vzero, 0u, p->act, step);
            if (step == 64u) hvx_storeu_f16_unaligned(out_row + ow0, res);
            else x1e_vstoreu_bytes(out_row + ow0, res, step * 2u);
        }
        } else {
            for (uint32_t ow = 0u; ow < p->W_out; ++ow) {
                float acc = bval;
                for (uint32_t kh = 0u; kh < 3u; ++kh) {
                    const int32_t ih = (int32_t)(oh * p->stride + kh) - (int32_t)p->pad;
                    if (ih < 0 || (uint32_t)ih >= p->H) continue;
                    const uint16_t *ir = (const uint16_t *)(in_c + (size_t)ih * p->W);
                    for (uint32_t kw = 0u; kw < 3u; ++kw) {
                        const int32_t iw = (int32_t)(ow * p->stride + kw) - (int32_t)p->pad;
                        if (iw >= 0 && (uint32_t)iw < p->W)
                            acc += x1e_h2f(ir[iw]) * x1e_h2f(((const uint16_t *)w_c)[kh * 3u + kw]);
                    }
                }
                ((uint16_t *)out_row)[ow] = x1e_f2h(x1e_apply_act(acc, p->act));
            }
        }
        idx += adv;
        oh += adv;
        if (oh >= p->H_out) {
            oh = 0u;
            if (++c >= p->C) { c = 0u; ++nb; }
        }
    }
}

/* ==================== Fast 4-Thread HVX DWConv5x5 (NCHW, stride 1/2, pad 0/2) ==================== */
typedef struct {
    uint32_t C, H, W, stride, pad, act, H_out, W_out, N_batch;
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16 *out;
} x1e_dwconv5_ctx_t;

/* NCHW 5x5 DWConv vertical sliding-window strip kernel (stride 1/2, arbitrary pad & width) */
static inline HVX_Vector x1e_dw5_strip_load(const __fp16 *row, int x, int width) {
    if (x >= width) return Q6_V_vzero();
    unsigned start = (x < 0) ? 0u : (unsigned)x;
    unsigned n = (unsigned)width - start;
    HVX_Vector v = x1e_ld_span_f16(row + start, (n < 64u) ? n : 64u);
    if (n < 64u) v = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * n), v, Q6_V_vzero());
    return (x < 0) ? Q6_V_vlalign_VVR(v, Q6_V_vzero(), (unsigned)(-2 * x)) : v;
}

static inline HVX_Vector x1e_dw5_strip_splat(const __fp16 *ptr) {
    uint16_t bits;
    __builtin_memcpy(&bits, ptr, 2u);
    return Q6_V_vsplat_R((unsigned)bits * 65537u);
}

static __attribute__((noinline)) void x1e_dwconv5_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_dwconv5_ctx_t *p = (const x1e_dwconv5_ctx_t *)vctx;
    const unsigned channels = p->N_batch * p->C;
    const unsigned chunk = (channels + nt - 1u) / nt;
    for (unsigned nc = tid * chunk; nc < channels && nc < (tid + 1u) * chunk; ++nc) {
        unsigned c = nc % p->C;
        const __fp16 *in = p->in + (size_t)nc * p->H * p->W;
        HVX_Vector weights[25];
        for (unsigned i = 0u; i < 25u; ++i) weights[i] = x1e_dw5_strip_splat(p->wt + c * 25u + i);
        HVX_Vector bias = p->bias ? x1e_dw5_strip_splat(p->bias + c) : Q6_V_vzero();
        HVX_VectorPair bias32 = Q6_Wqf32_vmpy_VhfVhf(bias, Q6_V_vsplat_R(0x3c003c00u));
        for (unsigned x = 0u; x < p->W_out; x += 64u) {
            const unsigned n = (p->W_out - x < 64u) ? (p->W_out - x) : 64u;
            const int sx = (int)(x * p->stride) - (int)p->pad;
            HVX_Vector row[5][5];
            for (unsigned y = 0u; y < p->H_out; ++y) {
                unsigned keep = y ? (5u - p->stride) : 0u;
                for (unsigned r = 0u; r < keep; ++r)
                    for (unsigned j = 0u; j < 5u; ++j) row[r][j] = row[r + p->stride][j];
                for (unsigned r = keep; r < 5u; ++r) {
                    unsigned iy = y * p->stride + r - p->pad;
                    if (iy >= p->H) {
                        for (unsigned j = 0u; j < 5u; ++j) row[r][j] = Q6_V_vzero();
                        continue;
                    }
                    const __fp16 *base = in + (size_t)iy * p->W;
                    HVX_Vector a = x1e_dw5_strip_load(base, sx, (int)p->W);
                    HVX_Vector b = x1e_dw5_strip_load(base, sx + 64, (int)p->W);
                    if (p->stride == 1u) {
                        row[r][0] = a;
                        for (unsigned j = 1u; j < 5u; ++j) row[r][j] = Q6_V_valign_VVR(b, a, 2u * j);
                    } else {
                        HVX_VectorPair ab = Q6_W_vdeal_VVR(b, a, -2);
                        HVX_Vector tail = x1e_dw5_strip_load(base, sx + 128, (int)p->W);
                        HVX_VectorPair de = Q6_W_vdeal_VVR(Q6_V_vzero(), tail, -2);
                        row[r][0] = Q6_V_lo_W(ab);
                        row[r][1] = Q6_V_hi_W(ab);
                        row[r][2] = Q6_V_valign_VVR(Q6_V_lo_W(de), row[r][0], 2u);
                        row[r][3] = Q6_V_valign_VVR(Q6_V_hi_W(de), row[r][1], 2u);
                        row[r][4] = Q6_V_valign_VVR(Q6_V_lo_W(de), row[r][0], 4u);
                    }
                }
                HVX_Vector even = Q6_V_lo_W(bias32), odd = Q6_V_hi_W(bias32);
                for (unsigned r = 0u; r < 5u; ++r) {
                    #pragma clang loop unroll(full)
                    for (unsigned j = 0u; j < 5u; ++j) {
                        HVX_VectorPair mul = Q6_Wqf32_vmpy_VhfVhf(row[r][j], weights[r * 5u + j]);
                        even = Q6_Vqf32_vadd_Vqf32Vqf32(even, Q6_V_lo_W(mul));
                        odd = Q6_Vqf32_vadd_Vqf32Vqf32(odd, Q6_V_hi_W(mul));
                    }
                }
                HVX_Vector value = qf32_even_odd_to_f16(even, odd);
                if (p->act) value = hmx_vec_add_bias_act_f16_n(value, Q6_V_vzero(), 0u, p->act, n);
                x1e_vstoreu_bytes(p->out + ((size_t)nc * p->H_out + y) * p->W_out + x, value, 2u * n);
            }
        }
    }
}

/* ==================== HMX W8A8 INT8 Driver (Method 8 & Graph Op 2) ==================== */
/* Supports A (FP16 quantized on-fly per row to U8, or direct U8), B (S8 [K,N] or [N,K]), scale + bias + act */
static __attribute__((noinline, minsize)) int x1e_hmx_gemm_w8a8(uint8_t *vtcm_base, uint32_t scratch_cap,
                                    uint32_t M, uint32_t N, uint32_t K, uint32_t flags,
                                    const void *A_ptr, const int8_t *B_s8,
                                    const float *w_scales, const __fp16 *bias, __fp16 *C_f16) {
    if (!vtcm_base || scratch_cap < 512u * 1024u) return -1;
    const uint32_t transB = (flags & X1E_NPU_GEMM_FLAG_TRANSB) ? 1u : 0u;
    const uint32_t a_is_u8 = (flags & (1u << 6)) ? 1u : 0u;
    const uint32_t act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;

    const uint32_t n_nt  = (N + 31u) >> 5;
    const uint32_t n_kt  = (K + 31u) >> 5;
    /* Activation and output tiles follow the weights and must stay 2 KiB
     * aligned. HMX ignores the low address bits, so an odd number of 1 KiB
     * weight tiles made it read the weights as activations. */
    const size_t wt_bytes  = ((size_t)n_nt * n_kt * 1024u + 2047u) & ~(size_t)2047u;
    const size_t col_ib_bytes = ((size_t)n_nt * 32u * 4u + 127u) & ~(size_t)127u;

    uint32_t M_blk = (M + 31u) & ~31u;
    if (M_blk > 256u) M_blk = 256u;
    while (M_blk > 32u) {
        uint32_t nr = (M_blk + 31u) >> 5;
        size_t need = (size_t)nr * n_kt * 2048u + wt_bytes + (size_t)nr * n_nt * 4096u
                    + col_ib_bytes + (size_t)M_blk * 4u + 128u + (a_is_u8 ? 0u : (size_t)M_blk * K) + 8192u;
        if (need <= scratch_cap) break;
        M_blk >>= 1;
    }
    const uint32_t n_r32_max = (M_blk + 31u) >> 5;
    const size_t act_cap = (size_t)n_r32_max * n_kt * 2048u;
    const size_t out_cap = (size_t)n_r32_max * n_nt * 4096u;
    const size_t aux_need = col_ib_bytes + (size_t)M_blk * 4u + 128u + (a_is_u8 ? 0u : (size_t)M_blk * K);
    if (act_cap + wt_bytes + out_cap + aux_need + 8192u > scratch_cap) {
        return -2;
    }

    uint8_t *vtcm_bias = vtcm_base;
    uint8_t *vtcm_wt   = vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF;
    uint8_t *vtcm_act  = vtcm_wt + wt_bytes;
    uint8_t *vtcm_out  = vtcm_act + act_cap;
    int32_t *col_ib    = (int32_t *)(vtcm_out + out_cap);
    float   *a_scales  = (float *)((uint8_t *)col_ib + col_ib_bytes);
    uint8_t *a_u8_tmp  = (uint8_t *)(a_scales + M_blk);
    a_u8_tmp = (uint8_t *)(((uintptr_t)a_u8_tmp + 127u) & ~(uintptr_t)127u);

    x1e_w8a8_pack_s8_tiles((int8_t *)vtcm_wt, B_s8, N, K, transB);

    /* Choose shift_p so 255 * K * 127 <= 32768 * 2^p */
    uint32_t max_mag = 255u * K * 127u;
    uint32_t shift_p = 0u;
    while ((32768u << shift_p) < max_mag && shift_p < 14u) shift_p++;

    int32_t rnd = (shift_p > 0u) ? (1 << (shift_p - 1u)) : 0;
    int32_t base_ib = (32768 << shift_p) + rnd;
    if (!a_is_u8) {
        for (uint32_t c = 0u; c < n_nt * 32u; ++c) {
            int32_t sum_w = 0;
            if (c < N) {
                for (uint32_t k = 0u; k < K; ++k) {
                    sum_w += (int32_t)(transB ? B_s8[(size_t)c * K + k] : B_s8[(size_t)k * N + c]);
                }
            }
            col_ib[c] = base_ib - 128 * sum_w;
        }
    }

    int w8_hvx_lrc = x1e_hvx_lock_scoped();
    int w8_hmx_lrc = x1e_hmx_hw_lock_scoped();
    x1e_w8a8_emit_bias_zp0(vtcm_bias, shift_p, 0);

    const uint32_t cvt_hi = hmx_cvt_ctrl(0, 0, 0, 1);
    const uint32_t cvt_lo = hmx_cvt_ctrl(0, 0, 1, 0);

    for (uint32_t m0 = 0u; m0 < M; m0 += M_blk) {
        const uint32_t m_cur = (M - m0 < M_blk) ? (M - m0) : M_blk;
        const uint32_t n_r32 = (m_cur + 31u) >> 5;

        if (a_is_u8) {
            for (uint32_t r = 0u; r < m_cur; ++r) a_scales[r] = 1.0f;
            x1e_w8a8_pack_u8_tiles(vtcm_act, (const uint8_t *)A_ptr, m0, m_cur, K, K);
        } else {
            const __fp16 *A_f16 = (const __fp16 *)A_ptr;
            for (uint32_t r = 0u; r < m_cur; ++r) {
                const __fp16 *row = A_f16 + (size_t)(m0 + r) * K;
                float amax = 0.0f;
                for (uint32_t k = 0u; k < K; ++k) {
                    float v = (float)row[k];
                    float av = v < 0.0f ? -v : v;
                    if (av > amax) amax = av;
                }
                float inv = (amax > 1e-12f) ? (127.0f / amax) : 0.0f;
                a_scales[r] = (amax > 1e-12f) ? (amax / 127.0f) : 0.0f;
                uint8_t *dst_u8 = a_u8_tmp + (size_t)r * K;
                for (uint32_t k = 0u; k < K; ++k) {
                    float qf = (float)row[k] * inv + 128.5f;
                    int32_t q = (int32_t)qf;
                    if (q < 1) q = 1;
                    if (q > 255) q = 255;
                    dst_u8[k] = (uint8_t)q;
                }
            }
            x1e_w8a8_pack_u8_tiles(vtcm_act, a_u8_tmp, 0u, m_cur, K, K);
        }

        for (uint32_t j = 0u; j < n_nt; ++j) {
            const uint8_t *wt_col = vtcm_wt + (size_t)j * n_kt * 1024u;
            if (!a_is_u8) {
                HVX_Vector v_ib = *(const HVX_Vector *)(col_ib + j * 32u);
                ((HVX_Vector *)vtcm_bias)[1] = v_ib;
                ((HVX_Vector *)vtcm_bias)[3] = v_ib;
                ((HVX_Vector *)vtcm_bias)[5] = v_ib;
                ((HVX_Vector *)vtcm_bias)[7] = v_ib;
            }
            for (uint32_t i = 0u; i < n_r32; ++i) {
                const uint8_t *act_row = vtcm_act + (size_t)i * n_kt * 2048u;
                uint8_t *out_tile = vtcm_out + ((size_t)i * n_nt + j) * 4096u;
                hmx_clracc_int();
                hmx_mac_tiles_u8_s8(act_row, wt_col, n_kt);
                hmx_set_bias_vtcm(vtcm_bias);
                hmx_cvt_ub(cvt_hi);
                hmx_store_cvt_sm(out_tile, 2047u);
                hmx_set_bias_vtcm(vtcm_bias + 512u);
                hmx_cvt_ub(cvt_lo);
                hmx_store_cvt_sm(out_tile + 2048u, 2047u);
            }
        }
        x1e_w8a8_unpack_hilo_to_f16(vtcm_out, C_f16, m0, m_cur, a_scales, w_scales, bias, shift_p, N, act);
    }

    x1e_hmx_hw_unlock_scoped(w8_hmx_lrc);
    x1e_hvx_unlock_scoped(w8_hvx_lrc);
    return 0;
}

/* ==================== EXEC_GRAPH Bytecode Engine (Method 10) ==================== */

typedef struct {
    void     *ptr;
    uint32_t  loc;
    uint32_t  dtype;
    uint32_t  byte_size;
    uint32_t  dims[4];
} x1e_gtensor_resolved_t;

static inline uint32_t x1e_gtensor_elms(const x1e_gtensor_resolved_t *t) {
    uint32_t e = 1u;
    for (int i = 0; i < 4; ++i) e *= (t->dims[i] ? t->dims[i] : 1u);
    return e;
}

/* Inline IEEE fp16 <-> fp32 bit conversions (round-to-nearest-even). Hexagon v73 has no scalar fp16
 * ALU, so a plain (float)h / (__fp16)f is a libcall (__extendhfsf2/__truncsfhf2) costing ~50 cycles. */
static inline float x1e_h2f(uint16_t h) {
    const uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    const uint32_t em = h & 0x7FFFu;
    uint32_t u;
    if (em >= 0x7C00u) u = 0x7F800000u | ((em & 0x3FFu) << 13);
    else if (em >= 0x0400u) u = (em << 13) + 0x38000000u;
    else { float f = (float)em * 5.9604644775390625e-8f; __builtin_memcpy(&u, &f, 4u); }
    u |= sign;
    float r;
    __builtin_memcpy(&r, &u, 4u);
    return r;
}

static inline uint16_t x1e_f2h(float x) {
    uint32_t u;
    __builtin_memcpy(&u, &x, 4u);
    const uint32_t sign = (u >> 16) & 0x8000u;
    u &= 0x7FFFFFFFu;
    uint32_t o;
    if (u >= 0x47800000u) {
        o = (u > 0x7F800000u) ? 0x7E00u : 0x7C00u;
    } else if (u < 0x38800000u) {
        float f;
        __builtin_memcpy(&f, &u, 4u);
        f += 0.5f;
        __builtin_memcpy(&o, &f, 4u);
        o -= 0x3F000000u;
    } else {
        const uint32_t mo = (u >> 13) & 1u;
        u += 0xC8000FFFu;
        u += mo;
        o = u >> 13;
    }
    return (uint16_t)(o | sign);
}

static inline float x1e_read_val(const x1e_gtensor_resolved_t *t, uint32_t idx) {
    if (t->dtype == X1E_NPU_DTYPE_FP32) return ((const float *)t->ptr)[idx];
    if (t->dtype == X1E_NPU_DTYPE_INT32) return (float)((const int32_t *)t->ptr)[idx];
    return x1e_h2f(((const uint16_t *)t->ptr)[idx]);
}

static inline int32_t x1e_read_i32(const x1e_gtensor_resolved_t *t, uint32_t idx) {
    if (t->dtype == X1E_NPU_DTYPE_INT32) return ((const int32_t *)t->ptr)[idx];
    if (t->dtype == X1E_NPU_DTYPE_FP32) return (int32_t)((const float *)t->ptr)[idx];
    return (int32_t)((const __fp16 *)t->ptr)[idx];
}

static inline void x1e_write_val(const x1e_gtensor_resolved_t *t, uint32_t idx, float v) {
    if (t->dtype == X1E_NPU_DTYPE_FP32) ((float *)t->ptr)[idx] = v;
    else if (t->dtype == X1E_NPU_DTYPE_INT32) ((int32_t *)t->ptr)[idx] = (int32_t)v;
    else ((uint16_t *)t->ptr)[idx] = x1e_f2h(v);
}

/* Same-dtype element copy without numeric conversion (data-movement ops) */
static inline void x1e_copy_elem(const x1e_gtensor_resolved_t *to, uint32_t di,
                                 const x1e_gtensor_resolved_t *ti, uint32_t si) {
    if (to->dtype == ti->dtype) {
        if (to->dtype == X1E_NPU_DTYPE_FP32 || to->dtype == X1E_NPU_DTYPE_INT32)
            ((uint32_t *)to->ptr)[di] = ((const uint32_t *)ti->ptr)[si];
        else if (to->dtype == X1E_NPU_DTYPE_INT8 || to->dtype == X1E_NPU_DTYPE_UINT8)
            ((uint8_t *)to->ptr)[di] = ((const uint8_t *)ti->ptr)[si];
        else
            ((uint16_t *)to->ptr)[di] = ((const uint16_t *)ti->ptr)[si];
        return;
    }
    x1e_write_val(to, di, x1e_read_val(ti, si));
}

static __attribute__((noinline)) float x1e_fast_logf(float x) {
    if (!(x > 0.0f)) return -30.0f;
    uint32_t u = 0u;
    __builtin_memcpy(&u, &x, 4u);
    int32_t exp2 = (int32_t)((u >> 23) & 0xFFu) - 127;
    uint32_t mu = (u & 0x007FFFFFu) | 0x3F800000u;
    float m = 1.0f;
    __builtin_memcpy(&m, &mu, 4u);
    if (m > 1.41421356f) { m *= 0.5f; exp2++; }
    float y = (m - 1.0f) / (m + 1.0f);
    float y2 = y * y;
    float lm = 2.0f * y * (1.0f + y2 * (0.33333333f + y2 * (0.20000000f + y2 * 0.14285714f)));
    return (float)exp2 * 0.69314718f + lm;
}

typedef struct {
    const x1e_npu_graph_op_t *op;
    const x1e_gtensor_resolved_t *ti;
    const x1e_gtensor_resolved_t *to;
} x1e_slice_pad_ctx_t;

static __attribute__((noinline, minsize)) void x1e_slice_fast_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_slice_pad_ctx_t *c = (const x1e_slice_pad_ctx_t *)vctx;
    const x1e_npu_graph_op_t *op = c->op;
    const x1e_gtensor_resolved_t *ti = c->ti;
    const x1e_gtensor_resolved_t *to = c->to;
    uint32_t id[4], od[4], b[4], s[4], is[4];
    for (int k = 0; k < 4; ++k) {
        id[k] = op->p[k] ? op->p[k] : 1u;
        b[k]  = op->p[4 + k];
        s[k]  = op->p[8 + k] ? op->p[8 + k] : 1u;
        od[k] = to->dims[k] ? to->dims[k] : 1u;
    }
    is[0] = id[1] * id[2] * id[3]; is[1] = id[2] * id[3]; is[2] = id[3]; is[3] = 1u;
    const uint32_t esz = (ti->dtype == X1E_NPU_DTYPE_FP16) ? 2u : 4u;
    /* Fast channel-slice / contiguous block slice (e.g. [1,Ci,H,W] -> [1,Co,H,W]): 4-thread HVX 128B */
    if (s[0] == 1u && s[1] == 1u && s[2] == 1u && s[3] == 1u &&
        od[2] == id[2] && od[3] == id[3] && b[2] == 0u && b[3] == 0u && od[0] == 1u) {
        const size_t tot_bytes = (size_t)od[1] * od[2] * od[3] * esz;
        const size_t src_off = (size_t)(b[0] * is[0] + b[1] * is[1]) * esz;
        const size_t chunk = (((tot_bytes + nt - 1u) / nt) + 127u) & ~(size_t)127u;
        const size_t off = (size_t)tid * chunk;
        if (off < tot_bytes) {
            const size_t len = (tot_bytes - off < chunk) ? (tot_bytes - off) : chunk;
            const uint8_t *sp = (const uint8_t *)ti->ptr + src_off + off;
            uint8_t *dp = (uint8_t *)to->ptr + off;
            size_t i = 0u;
            for (; i + 128u <= len; i += 128u) *(HVX_UVector *)(dp + i) = *(const HVX_UVector *)(sp + i);
            if (i < len) __builtin_memcpy(dp + i, sp + i, len - i);
        }
        return;
    }
    /* Fast last-dim 2->1 decimation (e.g. [1,1,4256,2] -> [1,1,4256,1] in fp16) */
    if (esz == 2u && od[3] == 1u && id[3] == 2u && b[3] <= 1u &&
        s[0] == 1u && s[1] == 1u && s[2] == 1u && b[2] == 0u && od[0] == 1u && od[1] == 1u) {
        const uint32_t N = od[2];
        const uint32_t chunk = (((N + nt - 1u) / nt) + 63u) & ~63u;
        const uint32_t i0 = tid * chunk;
        const uint32_t i1 = (i0 + chunk < N) ? (i0 + chunk) : N;
        if (i0 < i1) {
            const __fp16 *sp = (const __fp16 *)ti->ptr + (size_t)(b[0] * is[0] + b[1] * is[1]);
            __fp16 *dp = (__fp16 *)to->ptr;
            uint32_t i = i0;
            for (; i + 64u <= i1; i += 64u) {
                HVX_Vector a = *(const HVX_UVector *)(sp + 2u * i);
                HVX_Vector bv = *(const HVX_UVector *)(sp + 2u * i + 64u);
                HVX_VectorPair d = Q6_W_vdeal_VVR(bv, a, -2);
                *(HVX_UVector *)(dp + i) = b[3] ? Q6_V_hi_W(d) : Q6_V_lo_W(d);
            }
            for (; i < i1; ++i) ((uint16_t *)dp)[i] = ((const uint16_t *)sp)[2u * i + b[3]];
        }
        return;
    }
    if (s[2] == 1u && s[3] == 1u && od[3] == id[3] && b[3] == 0u) {
        const uint32_t planes = od[0] * od[1];
        const uint32_t chunk = (planes + nt - 1u) / nt;
        const uint32_t p0 = tid * chunk;
        const uint32_t p1 = (p0 + chunk < planes) ? (p0 + chunk) : planes;
        if (p0 >= p1) return;
        uint32_t o0 = p0 / od[1], o1 = p0 % od[1];
        const size_t copy_bytes = (size_t)od[2] * od[3] * esz;
        const size_t dst_plane = (size_t)od[2] * od[3];
        for (uint32_t p = p0; p < p1; ++p) {
            const size_t si = (size_t)(b[0] + o0 * s[0]) * is[0] + (size_t)(b[1] + o1 * s[1]) * is[1] + (size_t)b[2] * is[2];
            const size_t oi = (size_t)p * dst_plane;
            uint8_t *dp = (uint8_t *)to->ptr + oi * esz;
            const uint8_t *sp = (const uint8_t *)ti->ptr + si * esz;
            size_t k = 0u;
            for (; k + 128u <= copy_bytes; k += 128u) *(HVX_UVector *)(dp + k) = *(const HVX_UVector *)(sp + k);
            if (k < copy_bytes) __builtin_memcpy(dp + k, sp + k, copy_bytes - k);
            if (++o1 == od[1]) { o1 = 0u; ++o0; }
        }
        return;
    }
    const uint32_t rows = od[0] * od[1] * od[2];
    const uint32_t chunk = (rows + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < rows) ? (r0 + chunk) : rows;
    if (r0 >= r1) return;
    uint32_t o2 = r0 % od[2];
    uint32_t t01 = r0 / od[2];
    uint32_t o1 = t01 % od[1];
    uint32_t o0 = t01 / od[1];
    const size_t row_bytes = (size_t)od[3] * esz;
    for (uint32_t r = r0; r < r1; ++r) {
        const size_t si = (size_t)(b[0] + o0 * s[0]) * is[0] + (size_t)(b[1] + o1 * s[1]) * is[1] + (size_t)(b[2] + o2 * s[2]) * is[2] + b[3];
        const size_t oi = (size_t)r * od[3];
        __builtin_memcpy((uint8_t *)to->ptr + oi * esz, (const uint8_t *)ti->ptr + si * esz, row_bytes);
        if (++o2 == od[2]) {
            o2 = 0u;
            if (++o1 == od[1]) { o1 = 0u; ++o0; }
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_slice(const x1e_npu_graph_op_t *op,
                                                    const x1e_gtensor_resolved_t *ti,
                                                    const x1e_gtensor_resolved_t *to,
                                                    x1e_pool_run_fn_t pool_run_fn) {
    uint32_t id[4], od[4], b[4], s[4], is[4];
    for (int k = 0; k < 4; ++k) {
        id[k] = op->p[k] ? op->p[k] : 1u;
        b[k]  = op->p[4 + k];
        s[k]  = op->p[8 + k] ? op->p[8 + k] : 1u;
        od[k] = to->dims[k] ? to->dims[k] : 1u;
    }
    is[0] = id[1] * id[2] * id[3]; is[1] = id[2] * id[3]; is[2] = id[3]; is[3] = 1u;
    if (s[3] == 1u && ti->dtype == to->dtype &&
        (ti->dtype == X1E_NPU_DTYPE_FP16 || ti->dtype == X1E_NPU_DTYPE_FP32 || ti->dtype == X1E_NPU_DTYPE_INT32)) {
        const uint32_t rows = od[0] * od[1] * od[2];
        x1e_slice_pad_ctx_t ctx = { op, ti, to };
        pool_run_fn((rows * od[3] >= 4096u && rows >= 4u) ? 4u : 1u, x1e_slice_fast_worker, &ctx);
        return;
    }
    uint32_t oi = 0u;
    for (uint32_t o0 = 0u; o0 < od[0]; ++o0) {
        uint32_t b0 = (b[0] + o0 * s[0]) * is[0];
        for (uint32_t o1 = 0u; o1 < od[1]; ++o1) {
            uint32_t b1 = b0 + (b[1] + o1 * s[1]) * is[1];
            for (uint32_t o2 = 0u; o2 < od[2]; ++o2) {
                uint32_t b2 = b1 + (b[2] + o2 * s[2]) * is[2];
                for (uint32_t o3 = 0u; o3 < od[3]; ++o3)
                    x1e_copy_elem(to, oi++, ti, b2 + (b[3] + o3 * s[3]) * is[3]);
            }
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_tile(const x1e_npu_graph_op_t *op,
                                                   const x1e_gtensor_resolved_t *ti,
                                                   const x1e_gtensor_resolved_t *to) {
    uint32_t id[4], od[4], is[4];
    for (int k = 0; k < 4; ++k) {
        id[k] = op->p[k] ? op->p[k] : 1u;
        od[k] = to->dims[k] ? to->dims[k] : 1u;
    }
    is[0] = id[1] * id[2] * id[3]; is[1] = id[2] * id[3]; is[2] = id[3]; is[3] = 1u;
    uint32_t oi = 0u;
    for (uint32_t o0 = 0u; o0 < od[0]; ++o0) {
        uint32_t b0 = (o0 % id[0]) * is[0];
        for (uint32_t o1 = 0u; o1 < od[1]; ++o1) {
            uint32_t b1 = b0 + (o1 % id[1]) * is[1];
            for (uint32_t o2 = 0u; o2 < od[2]; ++o2) {
                uint32_t b2 = b1 + (o2 % id[2]) * is[2];
                for (uint32_t o3 = 0u; o3 < od[3]; ++o3)
                    x1e_copy_elem(to, oi++, ti, b2 + (o3 % id[3]));
            }
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_reduce(const x1e_npu_graph_op_t *op,
                                                     const x1e_gtensor_resolved_t *ti,
                                                     const x1e_gtensor_resolved_t *to) {
    const uint32_t kind = op->p[0];
    const uint32_t outer = op->p[1] ? op->p[1] : 1u;
    const uint32_t red   = op->p[2] ? op->p[2] : 1u;
    const uint32_t inner = op->p[3] ? op->p[3] : 1u;
    for (uint32_t o = 0u; o < outer; ++o) {
        for (uint32_t i = 0u; i < inner; ++i) {
            uint32_t dst = o * inner + i;
            if (kind == X1E_NPU_RED_MAX || kind == X1E_NPU_RED_ARGMAX) {
                float best = x1e_read_val(ti, (o * red) * inner + i);
                uint32_t best_r = 0u;
                for (uint32_t r = 1u; r < red; ++r) {
                    float v = x1e_read_val(ti, (o * red + r) * inner + i);
                    if (v > best) { best = v; best_r = r; }
                }
                x1e_write_val(to, dst, (kind == X1E_NPU_RED_ARGMAX) ? (float)best_r : best);
            } else if (kind == X1E_NPU_RED_SUM || kind == X1E_NPU_RED_MEAN) {
                float sum = 0.0f;
                for (uint32_t r = 0u; r < red; ++r) sum += x1e_read_val(ti, (o * red + r) * inner + i);
                if (kind == X1E_NPU_RED_MEAN) sum /= (float)red;
                x1e_write_val(to, dst, sum);
            } else { /* X1E_NPU_RED_LOGSUMEXP */
                float mx = x1e_read_val(ti, (o * red) * inner + i);
                for (uint32_t r = 1u; r < red; ++r) {
                    float v = x1e_read_val(ti, (o * red + r) * inner + i);
                    if (v > mx) mx = v;
                }
                float sum = 0.0f;
                for (uint32_t r = 0u; r < red; ++r) sum += x1e_fast_expf(x1e_read_val(ti, (o * red + r) * inner + i) - mx);
                x1e_write_val(to, dst, mx + x1e_fast_logf(sum));
            }
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_gather(const x1e_npu_graph_op_t *op,
                                                     const x1e_gtensor_resolved_t *ti,
                                                     const x1e_gtensor_resolved_t *tidx,
                                                     const x1e_gtensor_resolved_t *to) {
    const uint32_t outer    = op->p[0] ? op->p[0] : 1u;
    const uint32_t axis_dim = op->p[1] ? op->p[1] : 1u;
    const uint32_t inner    = op->p[2] ? op->p[2] : 1u;
    const uint32_t K        = op->p[3] ? op->p[3] : 1u;
    const uint32_t batch    = op->p[4] ? op->p[4] : 1u;
    for (uint32_t b = 0u; b < batch; ++b) {
        for (uint32_t o = 0u; o < outer; ++o) {
            for (uint32_t k = 0u; k < K; ++k) {
                int32_t idx = x1e_read_i32(tidx, b * K + k);
                if (idx < 0) idx += (int32_t)axis_dim;
                if (idx < 0) idx = 0;
                if ((uint32_t)idx >= axis_dim) idx = (int32_t)axis_dim - 1;
                size_t sb = ((size_t)(b * outer + o) * axis_dim + (uint32_t)idx) * inner;
                size_t db = ((size_t)(b * outer + o) * K + k) * inner;
                for (uint32_t i = 0u; i < inner; ++i) x1e_copy_elem(to, (uint32_t)(db + i), ti, (uint32_t)(sb + i));
            }
        }
    }
}

static inline void x1e_bcast_st4(const uint32_t d[4], const uint32_t od[4], uint32_t st[4]) {
    uint32_t s = 1u;
    for (int k = 3; k >= 0; --k) {
        uint32_t dk = d[k] ? d[k] : 1u;
        st[k] = (dk == 1u && od[k] > 1u) ? 0u : s;
        s *= dk;
    }
}

/* Forward declaration (defined after HVX load/store part helpers) */
static void x1e_op_cmp_select(const x1e_npu_graph_op_t *op,
                              const x1e_gtensor_resolved_t *ta,
                              const x1e_gtensor_resolved_t *tb,
                              const x1e_gtensor_resolved_t *tc,
                              const x1e_gtensor_resolved_t *to,
                              void (*pool_run_fn)(uint32_t, void (*)(uint32_t, uint32_t, void *), void *));

static inline void x1e_pad_fill_f16(uint16_t *p, uint32_t cnt, HVX_Vector vch) {
    uint32_t x = 0u;
    for (; x + 64u <= cnt; x += 64u) hvx_storeu_f16_unaligned((__fp16 *)(p + x), vch);
    if (x < cnt) x1e_vstoreu_bytes(p + x, vch, (cnt - x) * 2u);
}

static __attribute__((noinline, minsize)) void x1e_pad_const_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_slice_pad_ctx_t *c = (const x1e_slice_pad_ctx_t *)vctx;
    const x1e_npu_graph_op_t *op = c->op;
    const x1e_gtensor_resolved_t *ti = c->ti;
    const x1e_gtensor_resolved_t *to = c->to;
    float cval = 0.0f;
    __builtin_memcpy(&cval, &op->p[1], 4u);
    uint32_t id[4], pb[4], od[4], is[4];
    for (int k = 0; k < 4; ++k) {
        id[k] = op->p[2 + k] ? op->p[2 + k] : 1u;
        pb[k] = op->p[6 + k];
        od[k] = to->dims[k] ? to->dims[k] : 1u;
    }
    is[0] = id[1] * id[2] * id[3]; is[1] = id[2] * id[3]; is[2] = id[3]; is[3] = 1u;
    const uint16_t ch = x1e_f2h(cval);
    const HVX_Vector vch = Q6_V_vsplat_R(((uint32_t)ch << 16) | ch);
    uint16_t *dst = (uint16_t *)to->ptr;
    const uint16_t *src = (const uint16_t *)ti->ptr;
    const uint32_t rows = od[0] * od[1] * od[2];
    const uint32_t chunk = (rows + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < rows) ? (r0 + chunk) : rows;
    if (r0 >= r1) return;
    uint32_t o2 = r0 % od[2];
    uint32_t t01 = r0 / od[2];
    uint32_t o1 = t01 % od[1];
    uint32_t o0 = t01 / od[1];

    for (uint32_t r = r0; r < r1; ++r) {
        const int32_t i0 = (int32_t)o0 - (int32_t)pb[0];
        const int32_t i1 = (int32_t)o1 - (int32_t)pb[1];
        const int32_t i2 = (int32_t)o2 - (int32_t)pb[2];
        uint16_t *drow = dst + (size_t)r * od[3];
        if (i0 < 0 || i0 >= (int32_t)id[0] || i1 < 0 || i1 >= (int32_t)id[1] || i2 < 0 || i2 >= (int32_t)id[2]) {
            x1e_pad_fill_f16(drow, od[3], vch);
        } else {
            if (pb[3]) {
                if (pb[3] <= 8u) { for (uint32_t k = 0u; k < pb[3]; ++k) drow[k] = ch; }
                else x1e_pad_fill_f16(drow, pb[3], vch);
            }
            const uint16_t *srow = src + (size_t)(uint32_t)i0 * is[0] + (size_t)(uint32_t)i1 * is[1] + (size_t)(uint32_t)i2 * is[2];
            uint16_t *dc = drow + pb[3];
            uint32_t cx = 0u;
            for (; cx + 64u <= id[3]; cx += 64u) {
                HVX_Vector v = *(const HVX_UVector *)(srow + cx);
                *(HVX_UVector *)(dc + cx) = v;
            }
            if (cx < id[3]) __builtin_memcpy(dc + cx, srow + cx, (size_t)(id[3] - cx) * 2u);
            if (pb[3] + id[3] < od[3]) {
                const uint32_t tail = od[3] - pb[3] - id[3];
                if (tail <= 8u) { for (uint32_t k = 0u; k < tail; ++k) dc[id[3] + k] = ch; }
                else x1e_pad_fill_f16(dc + id[3], tail, vch);
            }
        }
        if (++o2 == od[2]) {
            o2 = 0u;
            if (++o1 == od[1]) { o1 = 0u; ++o0; }
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_pad(const x1e_npu_graph_op_t *op,
                                                  const x1e_gtensor_resolved_t *ti,
                                                  const x1e_gtensor_resolved_t *to,
                                                  x1e_pool_run_fn_t pool_run_fn) {
    const uint32_t mode = op->p[0];
    float cval = 0.0f;
    __builtin_memcpy(&cval, &op->p[1], 4u);
    uint32_t id[4], pb[4], od[4], is[4];
    for (int k = 0; k < 4; ++k) {
        id[k] = op->p[2 + k] ? op->p[2 + k] : 1u;
        pb[k] = op->p[6 + k];
        od[k] = to->dims[k] ? to->dims[k] : 1u;
    }
    is[0] = id[1] * id[2] * id[3]; is[1] = id[2] * id[3]; is[2] = id[3]; is[3] = 1u;
    uint32_t oi = 0u;
    if (mode == X1E_NPU_PAD_CONST && ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16 &&
        pb[3] + id[3] <= od[3]) {
        const uint32_t rows = od[0] * od[1] * od[2];
        x1e_slice_pad_ctx_t ctx = { op, ti, to };
        pool_run_fn((rows * od[3] >= 4096u && rows >= 4u) ? 4u : 1u, x1e_pad_const_worker, &ctx);
        return;
    }
    for (uint32_t o0 = 0u; o0 < od[0]; ++o0)
        for (uint32_t o1 = 0u; o1 < od[1]; ++o1)
            for (uint32_t o2 = 0u; o2 < od[2]; ++o2)
                for (uint32_t o3 = 0u; o3 < od[3]; ++o3) {
                    uint32_t oo[4] = { o0, o1, o2, o3 };
                    int oob = 0;
                    uint32_t ii[4];
                    for (int k = 0; k < 4; ++k) {
                        int32_t v = (int32_t)oo[k] - (int32_t)pb[k];
                        if (v < 0 || v >= (int32_t)id[k]) {
                            if (mode == X1E_NPU_PAD_CONST) { oob = 1; break; }
                            if (mode == X1E_NPU_PAD_REFLECT && id[k] > 1u) {
                                int32_t span = (int32_t)id[k] - 1;
                                while (v < 0 || v > span) v = (v < 0) ? -v : (2 * span - v);
                            } else {
                                if (v < 0) v = 0;
                                if (v >= (int32_t)id[k]) v = (int32_t)id[k] - 1;
                            }
                        }
                        ii[k] = (uint32_t)v;
                    }
                    if (oob) x1e_write_val(to, oi++, cval);
                    else x1e_copy_elem(to, oi++, ti, ii[0] * is[0] + ii[1] * is[1] + ii[2] * is[2] + ii[3]);
                }
}

/* ==================== Fast fp16 glue kernels (HVX, 4 threads, no soft-fp16 calls) ====================
 * Hexagon has no scalar fp16 ALU: every scalar (float)h / (__fp16)f is a call into __extendhfsf2 /
 * __truncsfhf2. The generic x1e_read_val/x1e_write_val loops therefore cost ~100+ cycles/element and
 * dominated cr_td (RESIZE+BIN_EW+CONCAT ~70% of 6.5 s). These paths keep everything in HVX. */

static inline HVX_Vector x1e_hvx_sf_to_hf_rne(HVX_Vector v) {
    const HVX_Vector sign = Q6_V_vand_VV(Q6_Vuw_vlsr_VuwR(v, 16), Q6_V_vsplat_R(0x8000u));
    const HVX_Vector absu = Q6_V_vand_VV(v, Q6_V_vsplat_R(0x7FFFFFFFu));
    const HVX_Vector v_2m14 = Q6_V_vsplat_R(0x38800000u);
    const HVX_Vector lsb = Q6_V_vand_VV(Q6_Vuw_vlsr_VuwR(absu, 13), Q6_V_vsplat_R(1u));
    const HVX_Vector rnd = Q6_Vw_vadd_VwVw(Q6_Vw_vadd_VwVw(absu, Q6_V_vsplat_R(0x00000FFFu)), lsb);
    const HVX_Vector h_norm = Q6_V_vor_VV(sign, Q6_Vuw_vlsr_VuwR(Q6_Vw_vsub_VwVw(rnd, Q6_V_vsplat_R(0x38000000u)), 13));
    const HVX_Vector sub_sum = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(absu, v_2m14));
    const HVX_Vector h_sub = Q6_V_vor_VV(sign, Q6_Vuw_vlsr_VuwR(Q6_Vw_vsub_VwVw(sub_sum, v_2m14), 13));
    const HVX_Vector h_ovf = Q6_V_vor_VV(sign, Q6_V_vsplat_R(0x7BFFu));
    const HVX_VectorPred q_norm = Q6_Q_vcmp_gt_VwVw(absu, Q6_V_vsplat_R(0x387FFFFFu));
    const HVX_VectorPred q_ovf  = Q6_Q_vcmp_gt_VwVw(rnd, Q6_V_vsplat_R(0x477FFFFFu));
    return Q6_V_vmux_QVV(q_ovf, h_ovf, Q6_V_vmux_QVV(q_norm, h_norm, h_sub));
}

/* Exact binary16 add/sub, 64 lanes. Three low bits carry guard, round and sticky.
 * Normalize to bit 14, so even a carry needs no right shift before rounding. */
static __attribute__((noinline)) HVX_Vector x1e_hvx_add_half(HVX_Vector a, HVX_Vector b, uint32_t sub) {
    const HVX_Vector zero = Q6_V_vzero(), one = Q6_V_vsplat_R(0x00010001);
    const HVX_Vector sign = Q6_V_vsplat_R(0x80008000), inf = Q6_V_vsplat_R(0x7c007c00);
    const HVX_Vector ax = a & ~sign, bx = b & ~sign;
    const HVX_Vector y = sub ? b ^ sign : b;
    const HVX_Vector hi = Q6_Vh_vmax_VhVh(ax,bx), lo = Q6_Vh_vmin_VhVh(ax,bx);
    const HVX_Vector top = Q6_V_vmux_QVV(Q6_Q_vcmp_gt_VhVh(bx,ax),y,a);
    const HVX_Vector eh = Q6_Vh_vmax_VhVh(one,Q6_Vuh_vlsr_VuhR(hi,10));
    const HVX_Vector el = Q6_Vh_vmax_VhVh(one,Q6_Vuh_vlsr_VuhR(lo,10));
    const HVX_Vector mh = Q6_Vh_vasl_VhR(Q6_Vh_vsub_VhVh(hi,Q6_Vh_vasl_VhR(Q6_Vh_vsub_VhVh(eh,one),10)),3);
    const HVX_Vector ml = Q6_Vh_vasl_VhR(Q6_Vh_vsub_VhVh(lo,Q6_Vh_vasl_VhR(Q6_Vh_vsub_VhVh(el,one),10)),3);
    const HVX_Vector delta = Q6_Vh_vmin_VhVh(Q6_Vh_vsub_VhVh(eh,el),Q6_V_vsplat_R(0x000e000e));
    HVX_Vector small = Q6_Vh_vlsr_VhVh(ml,delta);
    small |= Q6_V_vmux_QVV(Q6_Q_vcmp_eq_VhVh(Q6_Vh_vasl_VhVh(small,delta),ml),zero,one);
    const HVX_VectorPred same = Q6_Q_vcmp_eq_VhVh((a ^ y) & sign,zero);
    const HVX_Vector sum = Q6_V_vmux_QVV(same,Q6_Vh_vadd_VhVh(mh,small),Q6_Vh_vsub_VhVh(mh,small));
    const HVX_Vector shift = Q6_Vh_vmin_VhVh(eh,Q6_Vh_vsub_VhVh(Q6_Vuh_vcl0_Vuh(sum),one));
    const HVX_Vector norm = Q6_Vh_vasl_VhVh(sum,shift);
    const HVX_Vector inc = Q6_Vh_vadd_VhVh(Q6_V_vsplat_R(0x00070007),Q6_Vuh_vlsr_VuhR(norm,4)&one);
    const HVX_Vector rounded = Q6_Vuh_vlsr_VuhR(Q6_Vh_vadd_VhVh(norm,inc),4);
    const HVX_Vector exponent = Q6_Vh_vasl_VhR(Q6_Vh_vsub_VhVh(eh,shift),10);
    HVX_Vector result = Q6_Vuh_vmin_VuhVuh(inf,Q6_Vh_vadd_VhVh(exponent,rounded)) | (top & sign);
    result = Q6_V_vmux_QVV(Q6_Q_vcmp_eq_VhVh(sum,zero),a & y & sign,result);
    result = Q6_V_vmux_QVV(Q6_Q_vcmp_eq_VhVh(hi,inf),top,result);
    const HVX_Vector quiet = Q6_V_vsplat_R(0x02000200);
    result = Q6_V_vmux_QVV(Q6_Q_and_QQ(Q6_Q_not_Q(same),Q6_Q_vcmp_eq_VhVh(lo,inf)),inf|quiet,result);
    /* Match the probe's native NaN propagation order, including signaling inputs. */
    const HVX_Vector first = sub ? a : b, second = sub ? b : a;
    const HVX_Vector f = first & ~sign, s = second & ~sign;
    result = Q6_V_vmux_QVV(Q6_Q_vcmp_gt_VhVh(s,inf),second|quiet,result);
    result = Q6_V_vmux_QVV(Q6_Q_vcmp_gt_VhVh(f,inf),first|quiet,result);
    const HVX_VectorPred signaling = Q6_Q_and_QQ(Q6_Q_vcmp_gt_VhVh(s,inf),Q6_Q_vcmp_eq_VhVh(s & quiet,zero));
    return Q6_V_vmux_QVV(Q6_Q_and_QQ(signaling,Q6_Q_vcmp_eq_VhVh(f & (inf|quiet),inf|quiet)),second|quiet,result);
}

static inline HVX_Vector x1e_hvx_ew_f16(HVX_Vector va, HVX_Vector vb, uint32_t bop) {
    if (bop == X1E_NPU_BIN_MIN) return Q6_Vhf_vmin_VhfVhf(va, vb);
    if (bop == X1E_NPU_BIN_MAX) return Q6_Vhf_vmax_VhfVhf(va, vb);
    if (bop == X1E_NPU_BIN_MUL) {
        HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(va, vb);
        return qf32_even_odd_to_f16(Q6_V_lo_W(pr), Q6_V_hi_W(pr));
    }
    if (bop == X1E_NPU_BIN_ADD || bop == X1E_NPU_BIN_SUB) {
        return x1e_hvx_add_half(va, vb, bop == X1E_NPU_BIN_SUB ? 1u : 0u);
    }
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    HVX_VectorPair pa = Q6_Wqf32_vmpy_VhfVhf(va, v1);
    HVX_VectorPair pb = Q6_Wqf32_vmpy_VhfVhf(vb, v1);
    HVX_Vector re = Q6_Vqf32_vmpy_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(pa)),
                                         x1e_hvx_rcp_signed_sf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(pb))));
    HVX_Vector ro = Q6_Vqf32_vmpy_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(pa)),
                                         x1e_hvx_rcp_signed_sf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(pb))));
    return qf32_even_odd_to_f16(re, ro);
}

/* Store the first n (<64) halfwords of v without touching memory past ptr+n (bit copies only). */
static inline void x1e_hvx_store_part_f16(__fp16 *ptr, HVX_Vector v, uint32_t n) {
    if (n) x1e_vstoreu_bytes(ptr, v, 2u * (n > 64u ? 64u : n));
}

/* Load n (<=64) halfwords, zero-padded; never touches a 128B block holding no requested element. */
static inline HVX_Vector x1e_hvx_load_part_f16(const __fp16 *ptr, uint32_t n) {
    if (n >= 64u) return hvx_loadu_masked_f16(ptr, 64u);
    if (n == 0u) return Q6_V_vzero();
    return Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * n), x1e_ld_span_f16(ptr, n), Q6_V_vzero());
}

typedef struct {
    const __fp16 *a, *b;
    __fp16 *o;
    uint32_t rows, run, total;  /* rows of `run` elements; last row clipped to `total` */
    uint32_t b_mode;            /* 0: b follows a; 1: b scalar b[row % bC]; 2: b row vector (lastdim) */
    uint32_t bC, bop, act;
} x1e_ew_ctx_t;

static void x1e_ew_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_ew_ctx_t *p = (const x1e_ew_ctx_t *)vctx;
    const uint32_t chunk = (p->rows + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < p->rows) ? (r0 + chunk) : p->rows;
    for (uint32_t r = r0; r < r1; ++r) {
        const uint32_t base = r * p->run;
        if (base >= p->total) break;
        const uint32_t n = (p->total - base < p->run) ? (p->total - base) : p->run;
        const __fp16 *ap = p->a + base;
        __fp16 *op = p->o + base;
        HVX_Vector vbs = Q6_V_vzero();
        const __fp16 *bp = NULL;
        if (p->b_mode == 0u) bp = p->b + base;
        else if (p->b_mode == 2u) bp = p->b;
        else {
            uint16_t bits = ((const uint16_t *)p->b)[r % p->bC];
            vbs = Q6_V_vsplat_R(((uint32_t)bits << 16) | bits);
        }
        uint32_t i = 0u;
        if (p->act == X1E_NPU_ACT_NONE && p->bop == X1E_NPU_BIN_MUL) {
            for (; i + 64u <= n; i += 64u) {
                if ((i & 255u) == 0u && i + 1024u <= n) {
                    x1e_l2fetch_linear(ap + i + 512u, 512u);
                    if (bp) x1e_l2fetch_linear(bp + i + 512u, 512u);
                }
                HVX_Vector va = hvx_loadu_masked_f16(ap + i, 64u);
                HVX_Vector vb = bp ? hvx_loadu_masked_f16(bp + i, 64u) : vbs;
                HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(va, vb);
                hvx_storeu_f16_unaligned(op + i, qf32_even_odd_to_f16(Q6_V_lo_W(pr), Q6_V_hi_W(pr)));
            }
        } else if (p->act == X1E_NPU_ACT_NONE && (p->bop == X1E_NPU_BIN_ADD || p->bop == X1E_NPU_BIN_SUB)) {
            const uint32_t is_sub = (p->bop == X1E_NPU_BIN_SUB) ? 1u : 0u;
            for (; i + 64u <= n; i += 64u) {
                if ((i & 255u) == 0u && i + 1024u <= n) {
                    x1e_l2fetch_linear(ap + i + 512u, 512u);
                    if (bp) x1e_l2fetch_linear(bp + i + 512u, 512u);
                }
                HVX_Vector va = hvx_loadu_masked_f16(ap + i, 64u);
                HVX_Vector vb = bp ? hvx_loadu_masked_f16(bp + i, 64u) : vbs;
                hvx_storeu_f16_unaligned(op + i, x1e_hvx_add_half(va, vb, is_sub));
            }
        } else {
            for (; i + 64u <= n; i += 64u) {
                if ((i & 255u) == 0u && i + 1024u <= n) {
                    x1e_l2fetch_linear(ap + i + 512u, 512u);
                    if (bp) x1e_l2fetch_linear(bp + i + 512u, 512u);
                }
                HVX_Vector va = hvx_loadu_masked_f16(ap + i, 64u);
                HVX_Vector vb = bp ? hvx_loadu_masked_f16(bp + i, 64u) : vbs;
                hvx_storeu_f16_unaligned(op + i, hmx_vec_add_bias_act_f16(x1e_hvx_ew_f16(va, vb, p->bop), Q6_V_vzero(), 0u, p->act));
            }
        }
        if (i < n) {
            HVX_Vector va = x1e_hvx_load_part_f16(ap + i, n - i);
            HVX_Vector vb = bp ? x1e_hvx_load_part_f16(bp + i, n - i) : vbs;
            x1e_hvx_store_part_f16(op + i, hmx_vec_add_bias_act_f16(x1e_hvx_ew_f16(va, vb, p->bop), Q6_V_vzero(), 0u, p->act), n - i);
        }
    }
}

/* 4-thread HVX 4D-broadcast binary elementwise (fp16) */
typedef struct {
    const __fp16 *a, *b;
    __fp16 *o;
    uint32_t od[4], sa[4], sb[4];
    uint32_t bop, act;
} x1e_ew_bcast4_ctx_t;

static void x1e_ew_bcast4_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_ew_bcast4_ctx_t *p = (const x1e_ew_bcast4_ctx_t *)vctx;
    const uint32_t od1 = p->od[1], od2 = p->od[2], W = p->od[3];
    const uint32_t rows = p->od[0] * od1 * od2;
    const uint32_t chunk = (rows + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < rows) ? (r0 + chunk) : rows;
    const uint32_t sa3 = p->sa[3], sb3 = p->sb[3];

    for (uint32_t row = r0; row < r1; ++row) {
        const uint32_t o2 = row % od2;
        const uint32_t tmp0 = row / od2;
        const uint32_t o1 = tmp0 % od1;
        const uint32_t o0 = tmp0 / od1;
        const __fp16 *ap = p->a + (size_t)o0 * p->sa[0] + (size_t)o1 * p->sa[1] + (size_t)o2 * p->sa[2];
        const __fp16 *bp = p->b + (size_t)o0 * p->sb[0] + (size_t)o1 * p->sb[1] + (size_t)o2 * p->sb[2];
        __fp16 *op = p->o + (size_t)row * W;
        const HVX_Vector vas = sa3 ? Q6_V_vzero() : Q6_V_vsplat_R(((uint32_t)*(const uint16_t *)ap << 16) | *(const uint16_t *)ap);
        const HVX_Vector vbs = sb3 ? Q6_V_vzero() : Q6_V_vsplat_R(((uint32_t)*(const uint16_t *)bp << 16) | *(const uint16_t *)bp);
        uint32_t i = 0u;
        for (; i + 64u <= W; i += 64u) {
            HVX_Vector va = sa3 ? hvx_loadu_masked_f16(ap + i, 64u) : vas;
            HVX_Vector vb = sb3 ? hvx_loadu_masked_f16(bp + i, 64u) : vbs;
            HVX_Vector r = hmx_vec_add_bias_act_f16(x1e_hvx_ew_f16(va, vb, p->bop), Q6_V_vzero(), 0u, p->act);
            hvx_storeu_f16_unaligned(op + i, r);
        }
        if (i < W) {
            const uint32_t n = W - i;
            HVX_Vector va = sa3 ? x1e_hvx_load_part_f16(ap + i, n) : vas;
            HVX_Vector vb = sb3 ? x1e_hvx_load_part_f16(bp + i, n) : vbs;
            HVX_Vector r = hmx_vec_add_bias_act_f16(x1e_hvx_ew_f16(va, vb, p->bop), Q6_V_vzero(), 0u, p->act);
            x1e_hvx_store_part_f16(op + i, r, n);
        }
    }
}

/* 4-thread HVX unary activation (fp16 -> fp16) */
typedef struct {
    const __fp16 *in;
    __fp16 *out;
    uint32_t total, act;
} x1e_unary_ctx_t;

/* x * sigmoid(1.702 x), 128 elements per step using interleaved exp4 (adapted from Surface-X2). */
static __attribute__((noinline)) void x1e_gelu_sigmoid_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_unary_ctx_t *p = (const x1e_unary_ctx_t *)vctx;
    const uint32_t chunk = (((p->total + nt - 1u) / nt) + 127u) & ~127u, i0 = tid * chunk;
    if (i0 >= p->total) return;
    const uint32_t i1 = (i0 + chunk < p->total) ? (i0 + chunk) : p->total;
    const HVX_Vector v1h = Q6_V_vsplat_R(0x3C003C00u), vb = Q6_V_vsplat_R(x1e_f32_to_u32(1.702f)), vs = Q6_V_vsplat_R(0x80000000u);
    const HVX_Vector v1f = Q6_V_vsplat_R(x1e_f32_to_u32(1.0f)), v2f = Q6_V_vsplat_R(x1e_f32_to_u32(2.0f)), vm = Q6_V_vsplat_R(0x7EEEEBB3u);
    uint32_t i = i0;
    for (; i + 128u <= i1; i += 128u) {
        if (((i - i0) & 255u) == 0u && i + 1024u <= i1) x1e_l2fetch_linear(p->in + i + 512u, 512u);
        HVX_Vector x[4], t[4], y[4];
        for (uint32_t k = 0u; k < 2u; ++k) {
            const HVX_VectorPair w = Q6_Wqf32_vmpy_VhfVhf(hvx_loadu_masked_f16(p->in + i + 64u * k, 64u), v1h);
            x[2u * k] = Q6_Vsf_equals_Vqf32(Q6_V_lo_W(w)); x[2u * k + 1u] = Q6_Vsf_equals_Vqf32(Q6_V_hi_W(w));
        }
        for (uint32_t k = 0u; k < 4u; ++k) t[k] = Q6_V_vxor_VV(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(x[k], vb)), vs);
        x1e_hvx_exp4_sf(t);
        for (uint32_t k = 0u; k < 4u; ++k) t[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(v1f, t[k]));
        for (uint32_t k = 0u; k < 4u; ++k) y[k] = Q6_Vw_vsub_VwVw(vm, t[k]);
        for (int it = 0; it < 3; ++it) {
            HVX_Vector r[4];
            for (uint32_t k = 0u; k < 4u; ++k) r[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(t[k], y[k]));
            for (uint32_t k = 0u; k < 4u; ++k) r[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(v2f, r[k]));
            for (uint32_t k = 0u; k < 4u; ++k) y[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(y[k], r[k]));
        }
        for (uint32_t k = 0u; k < 2u; ++k)
            hvx_storeu_f16_unaligned(p->out + i + 64u * k, qf32_even_odd_to_f16(Q6_Vqf32_vmpy_VsfVsf(x[2u * k], y[2u * k]), Q6_Vqf32_vmpy_VsfVsf(x[2u * k + 1u], y[2u * k + 1u])));
    }
    for (; i < i1; i += 64u) {
        const uint32_t n = (i1 - i < 64u) ? (i1 - i) : 64u;
        x1e_hvx_store_part_f16(p->out + i, hmx_vec_add_bias_act_f16_n(x1e_hvx_load_part_f16(p->in + i, n), Q6_V_vzero(), 0u, p->act, n), n);
    }
}

static void x1e_unary_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_unary_ctx_t *p = (const x1e_unary_ctx_t *)vctx;
    const uint32_t chunk = (((p->total + nt - 1u) / nt) + 63u) & ~63u;
    const uint32_t i0 = tid * chunk;
    if (i0 >= p->total) return;
    const uint32_t i1 = (i0 + chunk < p->total) ? (i0 + chunk) : p->total;
    uint32_t i = i0;
    for (; i + 64u <= i1; i += 64u) {
        HVX_Vector vx = hvx_loadu_masked_f16(p->in + i, 64u);
        hvx_storeu_f16_unaligned(p->out + i, hmx_vec_add_bias_act_f16(vx, Q6_V_vzero(), 0u, p->act));
    }
    if (i < i1) {
        const uint32_t n = i1 - i;
        HVX_Vector vx = x1e_hvx_load_part_f16(p->in + i, n);
        x1e_hvx_store_part_f16(p->out + i, hmx_vec_add_bias_act_f16_n(vx, Q6_V_vzero(), 0u, p->act, n), n);
    }
}

/* 4-thread HVX 4D-broadcast compare/select (fp16, v73-compatible IEEE equality) */
typedef struct {
    const __fp16 *a, *b, *c;
    __fp16 *o;
    uint32_t od[4], sa[4], sb[4], sc[4];
    uint32_t mode;
} x1e_cmp_sel_ctx_t;

static void x1e_cmp_sel_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_cmp_sel_ctx_t *p = (const x1e_cmp_sel_ctx_t *)vctx;
    const uint32_t od1 = p->od[1], od2 = p->od[2], W = p->od[3];
    const uint32_t rows = p->od[0] * od1 * od2;
    const uint32_t chunk = (rows + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < rows) ? (r0 + chunk) : rows;
    const uint32_t sa3 = p->sa[3], sb3 = p->sb[3], sc3 = p->sc[3];
    const HVX_Vector v_zero = Q6_V_vzero();
    const HVX_Vector v_one = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector v_absm = Q6_V_vsplat_R(0x7FFF7FFFu);

    for (uint32_t row = r0; row < r1; ++row) {
        const uint32_t o2 = row % od2;
        const uint32_t tmp0 = row / od2;
        const uint32_t o1 = tmp0 % od1;
        const uint32_t o0 = tmp0 / od1;
        const __fp16 *ap = p->a + (size_t)o0 * p->sa[0] + (size_t)o1 * p->sa[1] + (size_t)o2 * p->sa[2];
        const __fp16 *bp = p->b + (size_t)o0 * p->sb[0] + (size_t)o1 * p->sb[1] + (size_t)o2 * p->sb[2];
        const __fp16 *cp = p->c ? (p->c + (size_t)o0 * p->sc[0] + (size_t)o1 * p->sc[1] + (size_t)o2 * p->sc[2]) : NULL;
        __fp16 *op = p->o + (size_t)row * W;
        const HVX_Vector vas = sa3 ? v_zero : Q6_V_vsplat_R(((uint32_t)*(const uint16_t *)ap << 16) | *(const uint16_t *)ap);
        const HVX_Vector vbs = sb3 ? v_zero : Q6_V_vsplat_R(((uint32_t)*(const uint16_t *)bp << 16) | *(const uint16_t *)bp);
        const HVX_Vector vcs = (cp && !sc3) ? Q6_V_vsplat_R(((uint32_t)*(const uint16_t *)cp << 16) | *(const uint16_t *)cp) : v_zero;
        for (uint32_t i = 0u; i < W; i += 64u) {
            const uint32_t n = (W - i < 64u) ? (W - i) : 64u;
            HVX_Vector va = sa3 ? x1e_hvx_load_part_f16(ap + i, n) : vas;
            HVX_Vector vb = sb3 ? x1e_hvx_load_part_f16(bp + i, n) : vbs;
            HVX_Vector r;
            if (p->mode == X1E_NPU_CMP_SELECT && cp) {
                HVX_Vector vc = sc3 ? x1e_hvx_load_part_f16(cp + i, n) : vcs;
                HVX_VectorPred qz = Q6_Q_vcmp_eq_VhVh(Q6_V_vand_VV(va, v_absm), v_zero);
                r = Q6_V_vmux_QVV(qz, vc, vb);
            } else {
                HVX_VectorPred q;
                if (p->mode == X1E_NPU_CMP_GE)      q = Q6_Q_not_Q(Q6_Q_vcmp_gt_VhfVhf(vb, va));
                else if (p->mode == X1E_NPU_CMP_GT) q = Q6_Q_vcmp_gt_VhfVhf(va, vb);
                else if (p->mode == X1E_NPU_CMP_LT) q = Q6_Q_vcmp_gt_VhfVhf(vb, va);
                else {
                    HVX_Vector ab_nz = Q6_V_vand_VV(Q6_V_vor_VV(va, vb), v_absm);
                    q = Q6_Q_or_QQ(Q6_Q_vcmp_eq_VhVh(va, vb), Q6_Q_vcmp_eq_VhVh(ab_nz, v_zero));
                }
                r = Q6_V_vmux_QVV(q, v_one, v_zero);
            }
            if (n == 64u) hvx_storeu_f16_unaligned(op + i, r);
            else x1e_hvx_store_part_f16(op + i, r, n);
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_cmp_select(const x1e_npu_graph_op_t *op,
                                                         const x1e_gtensor_resolved_t *ta,
                                                         const x1e_gtensor_resolved_t *tb,
                                                         const x1e_gtensor_resolved_t *tc,
                                                         const x1e_gtensor_resolved_t *to,
                                                         void (*pool_run_fn)(uint32_t, void (*)(uint32_t, uint32_t, void *), void *)) {
    const uint32_t mode = op->p[0];
    uint32_t od[4], sa[4], sb[4], sc[4] = {0u, 0u, 0u, 0u};
    for (int k = 0; k < 4; ++k) od[k] = to->dims[k] ? to->dims[k] : 1u;
    x1e_bcast_st4(ta->dims, od, sa);
    x1e_bcast_st4(tb->dims, od, sb);
    if (tc) x1e_bcast_st4(tc->dims, od, sc);
    if (ta->dtype == X1E_NPU_DTYPE_FP16 && tb->dtype == X1E_NPU_DTYPE_FP16 &&
        to->dtype == X1E_NPU_DTYPE_FP16 && (!tc || tc->dtype == X1E_NPU_DTYPE_FP16) &&
        sa[3] <= 1u && sb[3] <= 1u && (!tc || sc[3] <= 1u)) {
        x1e_cmp_sel_ctx_t ctx = {
            (const __fp16 *)ta->ptr, (const __fp16 *)tb->ptr,
            tc ? (const __fp16 *)tc->ptr : NULL, (__fp16 *)to->ptr,
            {od[0], od[1], od[2], od[3]}, {sa[0], sa[1], sa[2], sa[3]},
            {sb[0], sb[1], sb[2], sb[3]}, {sc[0], sc[1], sc[2], sc[3]}, mode
        };
        const uint32_t rows = od[0] * od[1] * od[2];
        const uint32_t elms = rows * od[3];
        pool_run_fn((elms >= 4096u && rows >= 4u) ? 4u : 1u, x1e_cmp_sel_worker, &ctx);
        return;
    }
    uint32_t oi = 0u;
    for (uint32_t o0 = 0u; o0 < od[0]; ++o0)
        for (uint32_t o1 = 0u; o1 < od[1]; ++o1)
            for (uint32_t o2 = 0u; o2 < od[2]; ++o2)
                for (uint32_t o3 = 0u; o3 < od[3]; ++o3) {
                    uint32_t ia = o0 * sa[0] + o1 * sa[1] + o2 * sa[2] + o3 * sa[3];
                    uint32_t ib = o0 * sb[0] + o1 * sb[1] + o2 * sb[2] + o3 * sb[3];
                    float a = x1e_read_val(ta, ia), b = x1e_read_val(tb, ib), res = 0.0f;
                    if (mode == X1E_NPU_CMP_SELECT && tc) {
                        uint32_t ic = o0 * sc[0] + o1 * sc[1] + o2 * sc[2] + o3 * sc[3];
                        res = (a != 0.0f) ? b : x1e_read_val(tc, ic);
                    } else if (mode == X1E_NPU_CMP_GE) res = (a >= b) ? 1.0f : 0.0f;
                    else if (mode == X1E_NPU_CMP_GT) res = (a > b) ? 1.0f : 0.0f;
                    else if (mode == X1E_NPU_CMP_LT) res = (a < b) ? 1.0f : 0.0f;
                    else res = (a == b) ? 1.0f : 0.0f;
                    x1e_write_val(to, oi++, res);
                }
}

/* 4-thread HVX NCHW fp16 pool for KH=2, sh=2, ph=0, sw=1, KW in {1,2}, pw in {0,1} */
typedef struct {
    const __fp16 *in;
    __fp16       *out;
    uint32_t      planes, Hi, Wi, Ho, Wo, KW, pw, is_max, act;
} x1e_pool2_sw1_ctx_t;

static __attribute__((noinline, minsize)) void x1e_pool2_sw1_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_pool2_sw1_ctx_t *p = (const x1e_pool2_sw1_ctx_t *)vctx;
    const uint32_t items = p->planes * p->Ho;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t it0 = tid * chunk;
    const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
    const HVX_Vector v_half = Q6_V_vsplat_R(0x38003800u); /* 0.5 */
    const HVX_Vector v_quar = Q6_V_vsplat_R(0x34003400u); /* 0.25 */
    const HVX_Vector v_ninf = Q6_V_vsplat_R(0xFBFFFBFFu); /* -65504.0 */
    const HVX_Vector v_zero = Q6_V_vzero();
    const uint32_t Wi = p->Wi, Wo = p->Wo;

    for (uint32_t it = it0; it < it1; ++it) {
        const uint32_t pl = it / p->Ho, oh = it - pl * p->Ho;
        const __fp16 *r0 = p->in + ((size_t)pl * p->Hi + 2u * oh) * Wi;
        const __fp16 *r1 = r0 + Wi;
        __fp16 *orow = p->out + ((size_t)pl * p->Ho + oh) * Wo;
        if (p->KW == 1u && p->pw == 0u) {
            for (uint32_t ow = 0u; ow < Wo; ow += 64u) {
                const uint32_t n = (Wo - ow < 64u) ? (Wo - ow) : 64u;
                HVX_Vector a = x1e_hvx_load_part_f16(r0 + ow, n);
                HVX_Vector b = x1e_hvx_load_part_f16(r1 + ow, n);
                HVX_Vector r;
                if (p->is_max) {
                    r = Q6_Vhf_vmax_VhfVhf(a, b);
                } else {
                    HVX_VectorPair m0 = Q6_Wqf32_vmpy_VhfVhf(a, v_half);
                    HVX_VectorPair m1 = Q6_Wqf32_vmpy_VhfVhf(b, v_half);
                    r = qf32_even_odd_to_f16(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(m0), Q6_V_lo_W(m1)),
                                             Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(m0), Q6_V_hi_W(m1)));
                }
                if (p->act != X1E_NPU_ACT_NONE) r = hmx_vec_add_bias_act_f16_n(r, v_zero, 0u, p->act, n);
                if (n == 64u) hvx_storeu_f16_unaligned(orow + ow, r);
                else x1e_hvx_store_part_f16(orow + ow, r, n);
            }
            continue;
        }
        /* KW == 2, sw == 1, pw in {0, 1} */
        const HVX_Vector v_oob = p->is_max ? v_ninf : v_zero;
        for (uint32_t ow = 0u; ow < Wo; ow += 64u) {
            const uint32_t n = (Wo - ow < 64u) ? (Wo - ow) : 64u;
            HVX_Vector aL, aR, bL, bR;
            if (p->pw == 0u) {
                aL = x1e_hvx_load_part_f16(r0 + ow, n);
                bL = x1e_hvx_load_part_f16(r1 + ow, n);
                const uint32_t nr = (ow + 1u + n <= Wi) ? n : ((Wi > ow + 1u) ? (Wi - ow - 1u) : 0u);
                aR = x1e_hvx_load_part_f16(r0 + ow + 1u, nr);
                bR = x1e_hvx_load_part_f16(r1 + ow + 1u, nr);
            } else {
                if (ow == 0u) {
                    const uint32_t nl = (n > 1u) ? ((n - 1u < Wi) ? (n - 1u) : Wi) : 0u;
                    aL = Q6_V_vlalign_VVR(x1e_hvx_load_part_f16(r0, nl), v_oob, 2u);
                    bL = Q6_V_vlalign_VVR(x1e_hvx_load_part_f16(r1, nl), v_oob, 2u);
                } else {
                    const uint32_t nl = (ow - 1u + n <= Wi) ? n : ((Wi > ow - 1u) ? (Wi - (ow - 1u)) : 0u);
                    aL = x1e_hvx_load_part_f16(r0 + ow - 1u, nl);
                    bL = x1e_hvx_load_part_f16(r1 + ow - 1u, nl);
                }
                const uint32_t nr = (ow + n <= Wi) ? n : ((Wi > ow) ? (Wi - ow) : 0u);
                aR = x1e_hvx_load_part_f16(r0 + ow, nr);
                bR = x1e_hvx_load_part_f16(r1 + ow, nr);
                if (nr < n && p->is_max) {
                    HVX_VectorPred qr = Q6_Q_vsetq_R(2u * nr);
                    aR = Q6_V_vmux_QVV(qr, aR, v_oob);
                    bR = Q6_V_vmux_QVV(qr, bR, v_oob);
                }
            }
            HVX_Vector r;
            if (p->is_max) {
                r = Q6_Vhf_vmax_VhfVhf(Q6_Vhf_vmax_VhfVhf(aL, aR), Q6_Vhf_vmax_VhfVhf(bL, bR));
            } else {
                HVX_VectorPair m0 = Q6_Wqf32_vmpy_VhfVhf(aL, v_quar);
                HVX_VectorPair m1 = Q6_Wqf32_vmpy_VhfVhf(aR, v_quar);
                HVX_VectorPair m2 = Q6_Wqf32_vmpy_VhfVhf(bL, v_quar);
                HVX_VectorPair m3 = Q6_Wqf32_vmpy_VhfVhf(bR, v_quar);
                HVX_Vector lo = Q6_Vqf32_vadd_Vqf32Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(m0), Q6_V_lo_W(m1)),
                                                        Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(m2), Q6_V_lo_W(m3)));
                HVX_Vector hi = Q6_Vqf32_vadd_Vqf32Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(m0), Q6_V_hi_W(m1)),
                                                        Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(m2), Q6_V_hi_W(m3)));
                r = qf32_even_odd_to_f16(lo, hi);
            }
            if (p->act != X1E_NPU_ACT_NONE) r = hmx_vec_add_bias_act_f16_n(r, v_zero, 0u, p->act, n);
            if (n == 64u) hvx_storeu_f16_unaligned(orow + ow, r);
            else x1e_hvx_store_part_f16(orow + ow, r, n);
        }
        if (p->pw == 1u && !p->is_max && Wi >= 1u) {
            float v0 = ((float)r0[0] + (float)r1[0]) * 0.5f;
            orow[0] = (__fp16)x1e_apply_act(v0, p->act);
            if (Wo > Wi) {
                float vl = ((float)r0[Wi - 1u] + (float)r1[Wi - 1u]) * 0.5f;
                orow[Wi] = (__fp16)x1e_apply_act(vl, p->act);
            }
        }
    }
}

/* 4-thread HVX LayerNorm / RMSNorm along contiguous last dim D (fp16) */
typedef struct {
    const __fp16 *in;
    const x1e_gtensor_resolved_t *tg, *tb;
    __fp16 *out;
    uint32_t R, D, is_layer, act;
    float eps;
    uint32_t tg_len, tb_len;
} x1e_layernorm_ctx_t;

static __attribute__((noinline, minsize)) void x1e_layernorm_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_layernorm_ctx_t *p = (const x1e_layernorm_ctx_t *)vctx;
    const uint32_t D = p->D;
    const uint32_t chunk = (p->R + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < p->R) ? (r0 + chunk) : p->R;
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector vzero = Q6_V_vzero();
    const __fp16 *gfp = (p->tg && p->tg->dtype == X1E_NPU_DTYPE_FP16) ? (const __fp16 *)p->tg->ptr : NULL;
    const __fp16 *bfp = (p->tb && p->tb->dtype == X1E_NPU_DTYPE_FP16) ? (const __fp16 *)p->tb->ptr : NULL;

    for (uint32_t r = r0; r < r1; ++r) {
        const __fp16 *row = p->in + (size_t)r * D;
        __fp16 *orow = p->out + (size_t)r * D;
        float mean = 0.0f;
        if (p->is_layer) {
            HVX_Vector acc_e = vzero, acc_o = vzero;
            for (uint32_t d = 0u; d < D; d += 64u) {
                const uint32_t n = (D - d < 64u) ? (D - d) : 64u;
                HVX_Vector vx = x1e_hvx_load_part_f16(row + d, n);
                HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
                acc_e = Q6_Vqf32_vadd_Vqf32Vqf32(acc_e, Q6_V_lo_W(wx));
                acc_o = Q6_Vqf32_vadd_Vqf32Vqf32(acc_o, Q6_V_hi_W(wx));
            }
            float tmp[32] __attribute__((aligned(128)));
            *(HVX_Vector *)tmp = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(acc_e, acc_o));
            float sum = 0.0f;
            for (uint32_t i = 0u; i < 32u; ++i) sum += tmp[i];
            mean = sum / (float)D;
        }
        const HVX_Vector vmean_sf = Q6_V_vsplat_R(x1e_f32_to_u32(mean));
        HVX_Vector vac_e = vzero, vac_o = vzero;
        for (uint32_t d = 0u; d < D; d += 64u) {
            const uint32_t n = (D - d < 64u) ? (D - d) : 64u;
            HVX_Vector vx = x1e_hvx_load_part_f16(row + d, n);
            HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
            HVX_Vector de = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), vmean_sf));
            HVX_Vector do_ = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), vmean_sf));
            if (n < 64u) {
                const uint32_t n_e = (n + 1u) >> 1;
                const uint32_t n_o = n >> 1;
                if (n_e < 32u) de = Q6_V_vmux_QVV(Q6_Q_vsetq_R(4u * n_e), de, vzero);
                if (n_o < 32u) do_ = Q6_V_vmux_QVV(Q6_Q_vsetq_R(4u * n_o), do_, vzero);
            }
            vac_e = Q6_Vqf32_vadd_Vqf32Vqf32(vac_e, Q6_Vqf32_vmpy_VsfVsf(de, de));
            vac_o = Q6_Vqf32_vadd_Vqf32Vqf32(vac_o, Q6_Vqf32_vmpy_VsfVsf(do_, do_));
        }
        float vtmp[32] __attribute__((aligned(128)));
        *(HVX_Vector *)vtmp = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(vac_e, vac_o));
        float var = 0.0f;
        for (uint32_t i = 0u; i < 32u; ++i) var += vtmp[i];
        const float inv_std = 1.0f / x1e_fast_sqrtf(var / (float)D + p->eps);
        const HVX_Vector vinv_sf = Q6_V_vsplat_R(x1e_f32_to_u32(inv_std));

        for (uint32_t d = 0u; d < D; d += 64u) {
            const uint32_t n = (D - d < 64u) ? (D - d) : 64u;
            HVX_Vector vx = x1e_hvx_load_part_f16(row + d, n);
            HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
            HVX_Vector de = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), vmean_sf));
            HVX_Vector do_ = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), vmean_sf));
            HVX_Vector ne = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(de, vinv_sf));
            HVX_Vector no_ = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(do_, vinv_sf));
            if (gfp && p->tg_len >= D) {
                HVX_VectorPair wg = Q6_Wqf32_vmpy_VhfVhf(x1e_hvx_load_part_f16(gfp + d, n), v1);
                ne = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(ne, Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wg))));
                no_ = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(no_, Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wg))));
            }
            if (bfp && p->tb_len >= D) {
                HVX_VectorPair wb = Q6_Wqf32_vmpy_VhfVhf(x1e_hvx_load_part_f16(bfp + d, n), v1);
                ne = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(ne, Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wb))));
                no_ = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(no_, Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wb))));
            }
            HVX_Vector res = qf32_even_odd_to_f16(Q6_Vqf32_vadd_VsfVsf(ne, vzero), Q6_Vqf32_vadd_VsfVsf(no_, vzero));
            if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16_n(res, vzero, 0u, p->act, n);
            if (n == 64u) hvx_storeu_f16_unaligned(orow + d, res);
            else x1e_hvx_store_part_f16(orow + d, res, n);
        }
    }
}

/* Exact 2x bilinear upsample, half-pixel centers (align_corners=0), NCHW fp16.
 * out[2k] = .75 t[k] + .25 t[k-1], out[2k+1] = .75 t[k] + .25 t[k+1] (edge-clamped), separable. */
#define X1E_RSZ2_MAXW 2048u
static uint16_t g_rsz2_row[4][64u + X1E_RSZ2_MAXW + 64u] __attribute__((aligned(128)));

typedef struct {
    const __fp16 *in;
    __fp16 *out;
    uint32_t planes, Hi, Wi;
} x1e_rsz2_ctx_t;

static void x1e_rsz_near2_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_rsz2_ctx_t *p = (const x1e_rsz2_ctx_t *)vctx;
    const uint32_t Hi = p->Hi, Wi = p->Wi, Ho = Hi * 2u, Wo = Wi * 2u;
    const uint32_t items = p->planes * Hi;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t it0 = tid * chunk;
    const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
    for (uint32_t it = it0; it < it1; ++it) {
        const uint32_t pl = it / Hi, ih = it % Hi;
        const __fp16 *src = p->in + ((size_t)pl * Hi + ih) * Wi;
        __fp16 *dst0 = p->out + ((size_t)pl * Ho + (size_t)ih * 2u) * Wo;
        __fp16 *dst1 = dst0 + Wo;
        uint32_t x = 0u;
        for (; x + 64u <= Wi; x += 64u) {
            const HVX_Vector v = hvx_loadu_masked_f16(src + x, 64u);
            const HVX_VectorPair vp = Q6_W_vshuff_VVR(v, v, -2);
            const HVX_Vector lo = Q6_V_lo_W(vp), hi = Q6_V_hi_W(vp);
            hvx_storeu_f16_unaligned(dst0 + 2u * x, lo);
            hvx_storeu_f16_unaligned(dst0 + 2u * x + 64u, hi);
            hvx_storeu_f16_unaligned(dst1 + 2u * x, lo);
            hvx_storeu_f16_unaligned(dst1 + 2u * x + 64u, hi);
        }
        if (x + 32u <= Wi) {
            const HVX_Vector v = x1e_hvx_load_part_f16(src + x, 32u);
            const HVX_VectorPair vp = Q6_W_vshuff_VVR(v, v, -2);
            const HVX_Vector lo = Q6_V_lo_W(vp);
            hvx_storeu_f16_unaligned(dst0 + 2u * x, lo);
            hvx_storeu_f16_unaligned(dst1 + 2u * x, lo);
            x += 32u;
        }
        const uint16_t *s16 = (const uint16_t *)src;
        uint16_t *d0 = (uint16_t *)dst0, *d1 = (uint16_t *)dst1;
        for (; x < Wi; ++x) {
            const uint16_t v = s16[x];
            d0[2u * x] = v; d0[2u * x + 1u] = v;
            d1[2u * x] = v; d1[2u * x + 1u] = v;
        }
    }
}

static inline HVX_Vector x1e_hvx_blend_f16(HVX_Vector a, HVX_Vector b) { /* .75a + .25b */
    HVX_VectorPair pa = Q6_Wqf32_vmpy_VhfVhf(a, Q6_V_vsplat_R(0x3A003A00u));
    HVX_VectorPair pb = Q6_Wqf32_vmpy_VhfVhf(b, Q6_V_vsplat_R(0x34003400u));
    return qf32_even_odd_to_f16(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(pa), Q6_V_lo_W(pb)),
                                Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(pa), Q6_V_hi_W(pb)));
}

static void x1e_rsz2_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_rsz2_ctx_t *p = (const x1e_rsz2_ctx_t *)vctx;
    const uint32_t Hi = p->Hi, Wi = p->Wi, Ho = Hi * 2u, Wo = Wi * 2u;
    if (Wi <= 63u && Wi > 0u) {
        const uint32_t items = p->planes * Hi;
        const uint32_t chunk = (items + nt - 1u) / nt;
        const uint32_t it0 = tid * chunk;
        const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
        const HVX_VectorPred q_left = Q6_Q_vsetq_R(2u);
        const HVX_VectorPred q_right = (Wi > 1u) ? Q6_Q_vsetq_R(2u * (Wi - 1u)) : Q6_Q_vsetq_R(0u);
        for (uint32_t it = it0; it < it1; ++it) {
            const uint32_t pl = it / Hi, k = it % Hi;
            const __fp16 *pin = p->in + (size_t)pl * Hi * Wi;
            const __fp16 *ra = pin + (size_t)k * Wi;
            const HVX_Vector vk = x1e_hvx_load_part_f16(ra, Wi);
            const HVX_Vector vp = (k > 0u) ? x1e_hvx_load_part_f16(ra - Wi, Wi) : vk;
            const HVX_Vector vn = (k + 1u < Hi) ? x1e_hvx_load_part_f16(ra + Wi, Wi) : vk;
            __fp16 *orow = p->out + ((size_t)pl * Ho + (size_t)k * 2u) * Wo;
            for (uint32_t pass = 0u; pass < 2u; ++pass) {
                HVX_Vector A = x1e_hvx_blend_f16(vk, pass ? vn : vp);
                HVX_Vector L = Q6_V_vmux_QVV(q_left, A, Q6_V_vlalign_VVR(A, A, 2u));
                HVX_Vector R = Q6_V_vmux_QVV(q_right, Q6_V_valign_VVR(A, A, 2u), A);
                HVX_VectorPair eo = Q6_W_vshuff_VVR(x1e_hvx_blend_f16(A, R), x1e_hvx_blend_f16(A, L), -2);
                __fp16 *od = orow + (pass ? Wo : 0u);
                if (Wi > 32u) {
                    hvx_storeu_f16_unaligned(od, Q6_V_lo_W(eo));
                    x1e_hvx_store_part_f16(od + 64, Q6_V_hi_W(eo), 2u * Wi - 64u);
                } else {
                    x1e_hvx_store_part_f16(od, Q6_V_lo_W(eo), 2u * Wi);
                }
            }
        }
        return;
    }
    uint16_t *tb = g_rsz2_row[tid & 3u];
    __fp16 *t = (__fp16 *)(tb + 64u);
    const uint32_t items = p->planes * Ho;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t it0 = tid * chunk;
    const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
    if (it0 >= it1) return;
    uint32_t pl = it0 / Ho, oh = it0 - pl * Ho;
    for (uint32_t it = it0; it < it1; ++it) {
        const uint32_t k = oh >> 1;
        const uint32_t kn = (oh & 1u) ? ((k + 1u < Hi) ? k + 1u : k) : (k ? k - 1u : 0u);
        const __fp16 *ra = p->in + ((size_t)pl * Hi + k) * Wi;
        const __fp16 *rb = p->in + ((size_t)pl * Hi + kn) * Wi;
        for (uint32_t j = 0u; j < Wi; j += 64u) {
            const uint32_t n = (Wi - j < 64u) ? (Wi - j) : 64u;
            HVX_Vector v = x1e_hvx_blend_f16(x1e_hvx_load_part_f16(ra + j, n), x1e_hvx_load_part_f16(rb + j, n));
            *(HVX_Vector *)(t + j) = v;
        }
        tb[63] = tb[64];
        tb[64u + Wi] = tb[64u + Wi - 1u];
        __fp16 *orow = p->out + ((size_t)pl * Ho + oh) * Wo;
        for (uint32_t j = 0u; j < Wi; j += 64u) {
            const uint32_t n = (Wi - j < 64u) ? (Wi - j) : 64u;
            HVX_Vector A = *(const HVX_Vector *)(t + j);
            HVX_Vector L = hvx_loadu_masked_f16(t + j - 1, 64u);
            HVX_Vector R = hvx_loadu_masked_f16(t + j + 1, 64u);
            HVX_VectorPair eo = Q6_W_vshuff_VVR(x1e_hvx_blend_f16(A, R), x1e_hvx_blend_f16(A, L), -2);
            __fp16 *od = orow + 2u * j;
            if (n == 64u) {
                hvx_storeu_f16_unaligned(od, Q6_V_lo_W(eo));
                hvx_storeu_f16_unaligned(od + 64, Q6_V_hi_W(eo));
            } else if (n > 32u) {
                hvx_storeu_f16_unaligned(od, Q6_V_lo_W(eo));
                x1e_hvx_store_part_f16(od + 64, Q6_V_hi_W(eo), 2u * n - 64u);
            } else {
                x1e_hvx_store_part_f16(od, Q6_V_lo_W(eo), 2u * n);
            }
        }
        if (++oh == Ho) { oh = 0u; ++pl; }
    }
}

/* 2x2 stride-2 pad-0 NCHW fp16 pool (max or avg): one output row per item */
typedef struct {
    const __fp16 *in;
    __fp16       *out;
    uint32_t      planes, Hi, Wi, Ho, Wo, is_max, act;
} x1e_pool22_ctx_t;

static void x1e_pool22_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_pool22_ctx_t *p = (const x1e_pool22_ctx_t *)vctx;
    const uint32_t items = p->planes * p->Ho;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t it0 = tid * chunk;
    const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
    const HVX_Vector vq = Q6_V_vsplat_R(0x34003400u); /* 0.25 */
    for (uint32_t it = it0; it < it1; ++it) {
        const uint32_t pl = it / p->Ho, oh = it - pl * p->Ho;
        const __fp16 *r0 = p->in + ((size_t)pl * p->Hi + 2u * oh) * p->Wi;
        const __fp16 *r1 = r0 + p->Wi;
        __fp16 *orow = p->out + ((size_t)pl * p->Ho + oh) * p->Wo;
        for (uint32_t ow = 0u; ow < p->Wo; ow += 64u) {
            const uint32_t n = (p->Wo - ow < 64u) ? (p->Wo - ow) : 64u;
            const uint32_t span = 2u * n;
            const uint32_t c0 = (span > 64u) ? 64u : span;
            const HVX_Vector a0 = x1e_ld_span_f16(r0 + 2u * ow, c0);
            const HVX_Vector b0 = x1e_ld_span_f16(r1 + 2u * ow, c0);
            const HVX_Vector a1 = (span > 64u) ? x1e_ld_span_f16(r0 + 2u * ow + 64u, span - 64u) : a0;
            const HVX_Vector b1 = (span > 64u) ? x1e_ld_span_f16(r1 + 2u * ow + 64u, span - 64u) : b0;
            const HVX_VectorPair da = Q6_W_vdeal_VVR(a1, a0, -2);
            const HVX_VectorPair db = Q6_W_vdeal_VVR(b1, b0, -2);
            HVX_Vector r;
            if (p->is_max) {
                r = Q6_Vhf_vmax_VhfVhf(Q6_Vhf_vmax_VhfVhf(Q6_V_lo_W(da), Q6_V_hi_W(da)),
                                       Q6_Vhf_vmax_VhfVhf(Q6_V_lo_W(db), Q6_V_hi_W(db)));
            } else {
                const HVX_VectorPair m0 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_lo_W(da), vq);
                const HVX_VectorPair m1 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_hi_W(da), vq);
                const HVX_VectorPair m2 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_lo_W(db), vq);
                const HVX_VectorPair m3 = Q6_Wqf32_vmpy_VhfVhf(Q6_V_hi_W(db), vq);
                HVX_Vector lo = Q6_Vqf32_vadd_Vqf32Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(m0), Q6_V_lo_W(m1)),
                                                        Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_lo_W(m2), Q6_V_lo_W(m3)));
                HVX_Vector hi = Q6_Vqf32_vadd_Vqf32Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(m0), Q6_V_hi_W(m1)),
                                                        Q6_Vqf32_vadd_Vqf32Vqf32(Q6_V_hi_W(m2), Q6_V_hi_W(m3)));
                r = Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(hi, lo));
            }
            if (p->act != X1E_NPU_ACT_NONE) r = hmx_vec_add_bias_act_f16(r, Q6_V_vzero(), 0u, p->act);
            if (n == 64u) hvx_storeu_f16_unaligned(orow + ow, r);
            else x1e_hvx_store_part_f16(orow + ow, r, n);
        }
    }
}

typedef struct {
    const __fp16 *ta;
    const __fp16 *tb;
    __fp16       *to;
    uint32_t      n_nt, n_ct, C;
} x1e_tile_nc_mul_ch_ctx_t;

static __attribute__((noinline, minsize)) void x1e_tile_nc_mul_ch_worker(uint32_t tid, uint32_t nt_thr, void *vctx) {
    const x1e_tile_nc_mul_ch_ctx_t *p = (const x1e_tile_nc_mul_ch_ctx_t *)vctx;
    const uint32_t chunk = (p->n_nt + nt_thr - 1u) / nt_thr;
    const uint32_t t0 = tid * chunk;
    uint32_t t1 = t0 + chunk;
    if (t1 > p->n_nt) t1 = p->n_nt;
    for (uint32_t ct = 0u; ct < p->n_ct; ++ct) {
        const uint32_t c_base = ct * 32u;
        HVX_Vector vb[16];
        for (uint32_t v = 0u; v < 16u; ++v) {
            const uint32_t c0 = c_base + 2u * v, c1 = c0 + 1u;
            uint16_t u0 = 0u, u1 = 0u;
            if (c0 < p->C) __builtin_memcpy(&u0, &p->tb[c0], 2u);
            if (c1 < p->C) __builtin_memcpy(&u1, &p->tb[c1], 2u);
            vb[v] = Q6_V_vsplat_R(((uint32_t)u1 << 16) | u0);
        }
        for (uint32_t nt = t0; nt < t1; ++nt) {
            const HVX_Vector *src = (const HVX_Vector *)(p->ta + ((size_t)nt * p->n_ct + ct) * X1E_HMX_TILE_ELMS);
            HVX_Vector *dst = (HVX_Vector *)(p->to + ((size_t)nt * p->n_ct + ct) * X1E_HMX_TILE_ELMS);
            for (uint32_t v = 0u; v < 16u; ++v) {
                const HVX_VectorPair w = Q6_Wqf32_vmpy_VhfVhf(src[v], vb[v]);
                dst[v] = Q6_Vhf_equals_Wqf32(w);
            }
        }
    }
}

typedef struct {
    const __fp16 *in;
    const x1e_gtensor_resolved_t *to;
    uint32_t C, HW, n_nt, n_ct, mean;
} x1e_tile_nc_rsum_ctx_t;

static __attribute__((noinline, minsize)) void x1e_tile_nc_rsum_worker(uint32_t tid, uint32_t nt_thr, void *vctx) {
    const x1e_tile_nc_rsum_ctx_t *p = (const x1e_tile_nc_rsum_ctx_t *)vctx;
    const uint32_t chunk = (p->n_ct + nt_thr - 1u) / nt_thr;
    const uint32_t c0 = tid * chunk;
    uint32_t c1 = c0 + chunk;
    if (c1 > p->n_ct) c1 = p->n_ct;
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector vzero = Q6_V_vzero();
    const float inv = (p->mean && p->HW > 0u) ? (1.0f / (float)p->HW) : 1.0f;
    for (uint32_t ct = c0; ct < c1; ++ct) {
        const uint32_t ch_base = ct * 32u;
        for (uint32_t v = 0u; v < 16u; ++v) {
            const uint32_t ch0 = ch_base + 2u * v, ch1 = ch0 + 1u;
            if (ch0 >= p->C) break;
            HVX_Vector alo = vzero, ahi = vzero;
            for (uint32_t nt = 0u; nt < p->n_nt; ++nt) {
                const HVX_Vector x = ((const HVX_Vector *)(p->in + ((size_t)nt * p->n_ct + ct) * X1E_HMX_TILE_ELMS))[v];
                const HVX_VectorPair w = Q6_Wqf32_vmpy_VhfVhf(x, v1);
                alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(w));
                ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(w));
            }
            float tlo[32] __attribute__((aligned(128)));
            float thi[32] __attribute__((aligned(128)));
            *(HVX_Vector *)tlo = Q6_Vsf_equals_Vqf32(alo);
            *(HVX_Vector *)thi = Q6_Vsf_equals_Vqf32(ahi);
            float s0 = 0.0f, s1 = 0.0f;
            for (uint32_t k = 0u; k < 32u; ++k) { s0 += tlo[k]; s1 += thi[k]; }
            x1e_write_val(p->to, ch0, s0 * inv);
            if (ch1 < p->C) x1e_write_val(p->to, ch1, s1 * inv);
        }
    }
}

/* fp16 sum/mean over contiguous rows (inner == 1): out[o] = reduce(in[o*red .. o*red+red)) */
typedef struct {
    const __fp16 *in;
    const x1e_gtensor_resolved_t *to;
    uint32_t outer, red, mean;
} x1e_rsum_ctx_t;

static void x1e_rsum_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_rsum_ctx_t *p = (const x1e_rsum_ctx_t *)vctx;
    const uint32_t chunk = (p->outer + nt - 1u) / nt;
    const uint32_t o0 = tid * chunk;
    const uint32_t o1 = (o0 + chunk < p->outer) ? (o0 + chunk) : p->outer;
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector vzero = Q6_V_vzero();
    for (uint32_t o = o0; o < o1; ++o) {
        const __fp16 *row = p->in + (size_t)o * p->red;
        HVX_Vector acc_lo = vzero, acc_hi = vzero;
        for (uint32_t k = 0u; k < p->red; k += 64u) {
            const uint32_t n = (p->red - k < 64u) ? (p->red - k) : 64u;
            HVX_Vector v = x1e_ld_span_f16(row + k, n);
            if (n < 64u) v = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * n), v, vzero);
            const HVX_VectorPair w = Q6_Wqf32_vmpy_VhfVhf(v, v1);
            acc_lo = Q6_Vqf32_vadd_Vqf32Vqf32(acc_lo, Q6_V_lo_W(w));
            acc_hi = Q6_Vqf32_vadd_Vqf32Vqf32(acc_hi, Q6_V_hi_W(w));
        }
        float tmp[32] __attribute__((aligned(128)));
        *(HVX_Vector *)tmp = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(acc_lo, acc_hi));
        float sum = 0.0f;
        for (uint32_t i = 0u; i < 32u; ++i) sum += tmp[i];
        if (p->mean) sum /= (float)p->red;
        x1e_write_val(p->to, o, sum);
    }
}

/* 4-thread HVX 128B memcpy (src/dst may be DDR or VTCM, any alignment) */
static void x1e_memcpy_4t_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const hmx_copy_4t_ctx_t *p = (const hmx_copy_4t_ctx_t *)vctx;
    const size_t chunk = (((p->bytes + nt - 1u) / nt) + 127u) & ~(size_t)127u;
    const size_t off = (size_t)tid * chunk;
    if (off >= p->bytes) return;
    const size_t len = (p->bytes - off < chunk) ? (p->bytes - off) : chunk;
    const uint8_t *s = p->src + off;
    uint8_t *d = p->dst + off;
    size_t i = 0u;
    for (; i + 128u <= len; i += 128u) {
        HVX_Vector v = *(const HVX_UVector *)(s + i);
        *(HVX_UVector *)(d + i) = v;
    }
    if (i < len) __builtin_memcpy(d + i, s + i, len - i);
}

/* Softmax over arbitrary axis: [outer, D, inner] */
typedef struct {
    const x1e_gtensor_resolved_t *ti, *to;
    uint32_t D, R, inner;
    HVX_Vector *room;           /* 2*D vectors per thread (4 threads), or NULL */
} x1e_softmax_ctx_t;

static __attribute__((noinline)) void x1e_softmax_axis_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_softmax_ctx_t *p = (const x1e_softmax_ctx_t *)vctx;
    const uint32_t outer = p->R, D = p->D, inner = p->inner;
    const uint32_t blks_per_o = (inner + 63u) >> 6;
    const uint32_t tot_items = outer * blks_per_o;
    const uint32_t chunk = (tot_items + nt - 1u) / nt;
    const uint32_t s0 = tid * chunk;
    const uint32_t s1 = (s0 + chunk < tot_items) ? (s0 + chunk) : tot_items;
    const __fp16 *src = (const __fp16 *)p->ti->ptr;
    __fp16 *dst = (__fp16 *)p->to->ptr;
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector v1f = Q6_V_vsplat_R(f32_to_u32(1.0f));
    HVX_Vector *kept = p->room ? p->room + (size_t)tid * 2u * D : NULL;

    for (uint32_t it = s0; it < s1; ++it) {
        const uint32_t o = it / blks_per_o;
        const uint32_t blk = it - o * blks_per_o;
        const uint32_t off = blk * 64u;
        const uint32_t n = (inner - off < 64u) ? (inner - off) : 64u;
        const size_t base = (size_t)o * D * inner + off;

        HVX_Vector vmax = x1e_ld_span_f16(src + base, n);
        for (uint32_t d = 1u; d < D; ++d) {
            HVX_Vector vx = x1e_ld_span_f16(src + base + (size_t)d * inner, n);
            vmax = Q6_Vhf_vmax_VhfVhf(vmax, vx);
        }
        HVX_VectorPair wmax = Q6_Wqf32_vmpy_VhfVhf(vmax, v1);
        HVX_Vector smax_e = Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wmax));
        HVX_Vector smax_o = Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wmax));

        HVX_Vector sum_e = Q6_V_vzero(), sum_o = Q6_V_vzero();
        uint32_t d4 = 0u;
        for (; n == 64u && d4 + 4u <= D; d4 += 4u) {
            HVX_Vector de[4], dq[4];
            for (uint32_t k = 0u; k < 4u; ++k) {
                HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(x1e_ld_span_f16(src + base + (size_t)(d4 + k) * inner, 64u), v1);
                de[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), smax_e));
                dq[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), smax_o));
            }
            x1e_hvx_exp4_sf(de); x1e_hvx_exp4_sf(dq);
            if (kept) for (uint32_t k = 0u; k < 4u; ++k) { kept[2u * (d4 + k)] = de[k]; kept[2u * (d4 + k) + 1u] = dq[k]; }
            for (uint32_t k = 0u; k < 4u; ++k) {
                sum_e = Q6_Vqf32_vadd_Vqf32Vqf32(sum_e, Q6_Vqf32_vmpy_VsfVsf(de[k], v1f));
                sum_o = Q6_Vqf32_vadd_Vqf32Vqf32(sum_o, Q6_Vqf32_vmpy_VsfVsf(dq[k], v1f));
            }
        }
        for (uint32_t d = d4; d < D; ++d) {
            HVX_Vector vx = x1e_ld_span_f16(src + base + (size_t)d * inner, n);
            HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
            HVX_Vector de = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), smax_e));
            HVX_Vector do_ = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), smax_o));
            HVX_Vector ee = x1e_hvx_exp_sf(de);
            HVX_Vector eo = x1e_hvx_exp_sf(do_);
            sum_e = Q6_Vqf32_vadd_Vqf32Vqf32(sum_e, Q6_Vqf32_vmpy_VsfVsf(ee, v1f));
            sum_o = Q6_Vqf32_vadd_Vqf32Vqf32(sum_o, Q6_Vqf32_vmpy_VsfVsf(eo, v1f));
        }
        HVX_Vector inv_e = x1e_hvx_rcp_sf(Q6_Vsf_equals_Vqf32(sum_e));
        HVX_Vector inv_o = x1e_hvx_rcp_sf(Q6_Vsf_equals_Vqf32(sum_o));
        for (d4 = 0u; n == 64u && d4 + 4u <= D; d4 += 4u) {
            HVX_Vector de[4], dq[4];
            if (kept) for (uint32_t k = 0u; k < 4u; ++k) { de[k] = kept[2u * (d4 + k)]; dq[k] = kept[2u * (d4 + k) + 1u]; }
            else {
                for (uint32_t k = 0u; k < 4u; ++k) {
                    HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(x1e_ld_span_f16(src + base + (size_t)(d4 + k) * inner, 64u), v1);
                    de[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), smax_e));
                    dq[k] = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), smax_o));
                }
                x1e_hvx_exp4_sf(de); x1e_hvx_exp4_sf(dq);
            }
            for (uint32_t k = 0u; k < 4u; ++k)
                hvx_storeu_f16_unaligned(dst + base + (size_t)(d4 + k) * inner, qf32_even_odd_to_f16(Q6_Vqf32_vmpy_VsfVsf(de[k], inv_e), Q6_Vqf32_vmpy_VsfVsf(dq[k], inv_o)));
        }
        for (uint32_t d = d4; d < D; ++d) {
            HVX_Vector vx = x1e_ld_span_f16(src + base + (size_t)d * inner, n);
            HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
            HVX_Vector ee = x1e_hvx_exp_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), smax_e)));
            HVX_Vector eo = x1e_hvx_exp_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), smax_o)));
            HVX_Vector res = qf32_even_odd_to_f16(Q6_Vqf32_vmpy_VsfVsf(ee, inv_e), Q6_Vqf32_vmpy_VsfVsf(eo, inv_o));
            if (n == 64u) hvx_storeu_f16_unaligned(dst + base + (size_t)d * inner, res);
            else x1e_vstoreu_bytes(dst + base + (size_t)d * inner, res, n * 2u);
        }
    }
}

/* Softmax over an axis of length 2 (rows of [a, b]): (sigmoid(a-b), sigmoid(b-a)) in fp32, 64 rows per step */
static void x1e_softmax2_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_softmax_ctx_t *p = (const x1e_softmax_ctx_t *)vctx;
    const uint32_t R = p->R, nb = R >> 6;
    const uint32_t chunk = (nb + nt - 1u) / nt;
    const uint32_t b0 = tid * chunk, b1 = (b0 + chunk < nb) ? (b0 + chunk) : nb;
    const __fp16 *src = (const __fp16 *)p->ti->ptr;
    __fp16 *dst = (__fp16 *)p->to->ptr;
    const HVX_Vector v1h = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector vzero = Q6_V_vzero();
    const HVX_Vector vsign = Q6_V_vsplat_R(0x80000000u);
    for (uint32_t b = b0; b < b1; ++b) {
        const __fp16 *x = src + (size_t)b * 128u;
        const HVX_VectorPair d = Q6_W_vdeal_VVR(*(const HVX_UVector *)(x + 64u), *(const HVX_UVector *)x, -2);
        const HVX_VectorPair wa = Q6_Wqf32_vmpy_VhfVhf(Q6_V_lo_W(d), v1h);  /* a: even / odd rows */
        const HVX_VectorPair wb = Q6_Wqf32_vmpy_VhfVhf(Q6_V_hi_W(d), v1h);  /* b */
        const HVX_Vector de = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wa)), Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wb))));
        const HVX_Vector dod = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wa)), Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wb))));
        const HVX_Vector sae = x1e_hvx_sigmoid_sf(de), sao = x1e_hvx_sigmoid_sf(dod);
        const HVX_Vector sbe = x1e_hvx_sigmoid_sf(Q6_V_vxor_VV(de, vsign)), sbo = x1e_hvx_sigmoid_sf(Q6_V_vxor_VV(dod, vsign));
        const HVX_Vector ra = qf32_even_odd_to_f16(Q6_Vqf32_vadd_VsfVsf(sae, vzero), Q6_Vqf32_vadd_VsfVsf(sao, vzero));
        const HVX_Vector rb = qf32_even_odd_to_f16(Q6_Vqf32_vadd_VsfVsf(sbe, vzero), Q6_Vqf32_vadd_VsfVsf(sbo, vzero));
        const HVX_VectorPair o = Q6_W_vshuff_VVR(rb, ra, -2);
        __fp16 *y = dst + (size_t)b * 128u;
        hvx_storeu_f16_unaligned(y, Q6_V_lo_W(o));
        hvx_storeu_f16_unaligned(y + 64u, Q6_V_hi_W(o));
    }
    if (tid + 1u == nt) {
        const uint16_t *s16 = (const uint16_t *)src;
        uint16_t *d16 = (uint16_t *)dst;
        for (uint32_t r = nb << 6; r < R; ++r) {
            const float a = x1e_h2f(s16[2u * r]), bb = x1e_h2f(s16[2u * r + 1u]);
            const float mx = (a > bb) ? a : bb;
            const float ea = x1e_fast_expf(a - mx), eb = x1e_fast_expf(bb - mx);
            const float inv = 1.0f / (ea + eb);
            d16[2u * r] = x1e_f2h(ea * inv);
            d16[2u * r + 1u] = x1e_f2h(eb * inv);
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_softmax_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_softmax_ctx_t *p = (const x1e_softmax_ctx_t *)vctx;
    const uint32_t chunk = (p->R + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < p->R) ? (r0 + chunk) : p->R;
    const uint32_t D = p->D;
    if (D <= 64u && p->ti->dtype == X1E_NPU_DTYPE_FP16 && p->to->dtype == X1E_NPU_DTYPE_FP16) {
        const uint16_t *src = (const uint16_t *)p->ti->ptr;
        uint16_t *dst = (uint16_t *)p->to->ptr;
        float ev[64];
        for (uint32_t r = r0; r < r1; ++r) {
            const uint16_t *x = src + (size_t)r * D;
            float mx = x1e_h2f(x[0]);
            for (uint32_t d = 0u; d < D; ++d) { ev[d] = x1e_h2f(x[d]); if (ev[d] > mx) mx = ev[d]; }
            float sum = 0.0f;
            for (uint32_t d = 0u; d < D; ++d) { ev[d] = x1e_fast_expf(ev[d] - mx); sum += ev[d]; }
            const float inv = (sum > 0.0f) ? (1.0f / sum) : 0.0f;
            uint16_t *y = dst + (size_t)r * D;
            for (uint32_t d = 0u; d < D; ++d) y[d] = x1e_f2h(ev[d] * inv);
        }
        return;
    }
    if (D > 64u && p->ti->dtype == X1E_NPU_DTYPE_FP16 && p->to->dtype == X1E_NPU_DTYPE_FP16) {
        /* 3-pass streaming HVX softmax for arbitrary D > 64 (zero large stack arrays) */
        const __fp16 *src = (const __fp16 *)p->ti->ptr;
        __fp16 *dst = (__fp16 *)p->to->ptr;
        const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
        const HVX_Vector v1f = Q6_V_vsplat_R(x1e_f32_to_u32(1.0f));
        const HVX_Vector v_ninf = Q6_V_vsplat_R(0xFBFFFBFFu);
        const HVX_Vector vzero = Q6_V_vzero();
        for (uint32_t r = r0; r < r1; ++r) {
            const __fp16 *x = src + (size_t)r * D;
            __fp16 *y = dst + (size_t)r * D;

            HVX_Vector vmax = v_ninf;
            for (uint32_t d = 0u; d < D; d += 64u) {
                const uint32_t n = (D - d < 64u) ? (D - d) : 64u;
                HVX_Vector vx = x1e_hvx_load_part_f16(x + d, n);
                if (n < 64u) vx = Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * n), vx, v_ninf);
                vmax = Q6_Vhf_vmax_VhfVhf(vmax, vx);
            }
            __fp16 mx_buf[64] __attribute__((aligned(128)));
            *(HVX_Vector *)mx_buf = vmax;
            float mx = (float)mx_buf[0];
            for (uint32_t i = 1u; i < 64u; ++i) {
                float v = (float)mx_buf[i];
                if (v > mx) mx = v;
            }
            const HVX_Vector vsmax = Q6_V_vsplat_R(x1e_f32_to_u32(mx));

            HVX_Vector sum_e = vzero, sum_o = vzero;
            float tail_sum = 0.0f;
            for (uint32_t d = 0u; d < D; d += 64u) {
                const uint32_t n = (D - d < 64u) ? (D - d) : 64u;
                HVX_Vector vx = x1e_hvx_load_part_f16(x + d, n);
                HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
                HVX_Vector ee = x1e_hvx_exp_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), vsmax)));
                HVX_Vector eo = x1e_hvx_exp_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), vsmax)));
                if (n == 64u) {
                    sum_e = Q6_Vqf32_vadd_Vqf32Vqf32(sum_e, Q6_Vqf32_vmpy_VsfVsf(ee, v1f));
                    sum_o = Q6_Vqf32_vadd_Vqf32Vqf32(sum_o, Q6_Vqf32_vmpy_VsfVsf(eo, v1f));
                } else {
                    float eb[32] __attribute__((aligned(128))), ob[32] __attribute__((aligned(128)));
                    *(HVX_Vector *)eb = ee;
                    *(HVX_Vector *)ob = eo;
                    for (uint32_t i = 0u; i < n; ++i) tail_sum += (i & 1u) ? ob[i >> 1] : eb[i >> 1];
                }
            }
            float stmp[32] __attribute__((aligned(128)));
            *(HVX_Vector *)stmp = Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vqf32(sum_e, sum_o));
            float sum = tail_sum;
            for (uint32_t i = 0u; i < 32u; ++i) sum += stmp[i];
            const float inv = (sum > 0.0f) ? (1.0f / sum) : 0.0f;
            const HVX_Vector vinv = Q6_V_vsplat_R(x1e_f32_to_u32(inv));

            for (uint32_t d = 0u; d < D; d += 64u) {
                const uint32_t n = (D - d < 64u) ? (D - d) : 64u;
                HVX_Vector vx = x1e_hvx_load_part_f16(x + d, n);
                HVX_VectorPair wx = Q6_Wqf32_vmpy_VhfVhf(vx, v1);
                HVX_Vector ee = x1e_hvx_exp_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_lo_W(wx)), vsmax)));
                HVX_Vector eo = x1e_hvx_exp_sf(Q6_Vsf_equals_Vqf32(Q6_Vqf32_vsub_VsfVsf(Q6_Vsf_equals_Vqf32(Q6_V_hi_W(wx)), vsmax)));
                HVX_Vector res = qf32_even_odd_to_f16(Q6_Vqf32_vmpy_VsfVsf(ee, vinv), Q6_Vqf32_vmpy_VsfVsf(eo, vinv));
                if (n == 64u) hvx_storeu_f16_unaligned(y + d, res);
                else x1e_hvx_store_part_f16(y + d, res, n);
            }
        }
        return;
    }
    for (uint32_t r = r0; r < r1; ++r) {
        const uint32_t base = r * D;
        float mx = x1e_read_val(p->ti, base);
        for (uint32_t d = 1u; d < D; ++d) {
            float v = x1e_read_val(p->ti, base + d);
            if (v > mx) mx = v;
        }
        float sum = 0.0f;
        for (uint32_t d = 0u; d < D; ++d) {
            float e = x1e_fast_expf(x1e_read_val(p->ti, base + d) - mx);
            x1e_write_val(p->to, base + d, e);
            sum += e;
        }
        const float inv = (sum > 0.0f) ? (1.0f / sum) : 0.0f;
        for (uint32_t d = 0u; d < D; ++d) x1e_write_val(p->to, base + d, x1e_read_val(p->to, base + d) * inv);
    }
}

/* [S][C][P] -> [S][P][C] for C in {2,4,8,16} (NCHW -> NHWC with H*W merged): load C channel vectors of 64 pixels,
 * then log2(C) rounds of vshuff at doubling granularity interleave them into C output vectors. */
typedef struct { const __fp16 *in; __fp16 *out; uint32_t S, C, P; } x1e_nc2pc_ctx_t;

static void x1e_nc2pc_pow2_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_nc2pc_ctx_t *p = (const x1e_nc2pc_ctx_t *)vctx;
    const uint32_t C = p->C, P = p->P;
    const uint32_t nb = (P + 63u) >> 6, tot = p->S * nb;
    const uint32_t chunk = (tot + nt - 1u) / nt;
    const uint32_t b0 = tid * chunk, b1 = (b0 + chunk < tot) ? (b0 + chunk) : tot;
    const HVX_Vector vzero = Q6_V_vzero();
    for (uint32_t blk = b0; blk < b1; ++blk) {
        const uint32_t s = blk / nb, p0 = (blk - s * nb) << 6;
        const uint32_t n = (P - p0 < 64u) ? (P - p0) : 64u;
        HVX_Vector v[16], t[16];
        const __fp16 *src = p->in + ((size_t)s * C) * P + p0;
        for (uint32_t c = 0u; c < C; ++c) {
            const __fp16 *sc = src + (size_t)c * P;
            v[c] = (n == 64u) ? *(const HVX_UVector *)sc : Q6_V_vmux_QVV(Q6_Q_vsetq_R(2u * n), x1e_ld_span_f16(sc, n), vzero);
        }
        int g = 2;
        for (uint32_t streams = C, len = 1u; streams > 1u; streams >>= 1, len <<= 1, g <<= 1) {
            for (uint32_t k = 0u; k < (streams >> 1); ++k) {
                for (uint32_t j = 0u; j < len; ++j) {
                    const HVX_VectorPair w = Q6_W_vshuff_VVR(v[(2u * k + 1u) * len + j], v[2u * k * len + j], -g);
                    t[2u * k * len + 2u * j] = Q6_V_lo_W(w);
                    t[2u * k * len + 2u * j + 1u] = Q6_V_hi_W(w);
                }
            }
            for (uint32_t c = 0u; c < C; ++c) v[c] = t[c];
        }
        __fp16 *dst = p->out + ((size_t)s * P + p0) * C;
        /* Clang 21 can truncate the hardware loop to full vectors. Keep the tail outside it. */
        const uint32_t full = (n * C) / 64u;
        const uint32_t tail = (n * C) % 64u;
        for (uint32_t c = 0u; c < full; ++c)
            hvx_storeu_f16_unaligned(dst + (size_t)c * 64u, v[c]);
        if (tail)
            x1e_vstoreu_bytes(dst + (size_t)full * 64u, v[full], 2u * tail);
    }
}

/* Generic 4-D transpose, split over the outermost two source dims */
typedef struct {
    const x1e_gtensor_resolved_t *ti, *to;
    uint32_t d[4], perm[4], os[4];
} x1e_transpose_ctx_t;

static void x1e_transpose_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_transpose_ctx_t *p = (const x1e_transpose_ctx_t *)vctx;
    uint32_t ost[4];
    for (int k = 0; k < 4; ++k) ost[p->perm[k]] = p->os[k]; /* dest stride per source axis */
    const uint32_t d0 = p->d[0], d1 = p->d[1], d2 = p->d[2], d3 = p->d[3];
    const int is_f16 = (p->to->dtype == X1E_NPU_DTYPE_FP16 && p->ti->dtype == X1E_NPU_DTYPE_FP16);

    /* Fast Path 1: inner dim d3 stays contiguous (ost[3] == 1, e.g. perm=[0,2,1,3]) */
    if (is_f16 && ost[3] == 1u) {
        const uint32_t rows = d0 * d1 * d2;
        const uint32_t chunk = (rows + nt - 1u) / nt;
        const uint32_t r0 = tid * chunk;
        const uint32_t r1 = (r0 + chunk < rows) ? (r0 + chunk) : rows;
        const __fp16 *sbase = (const __fp16 *)p->ti->ptr;
        __fp16 *dbase = (__fp16 *)p->to->ptr;
        const size_t row_bytes = (size_t)d3 * 2u;
        for (uint32_t r = r0; r < r1; ++r) {
            const uint32_t a = r / d2, i2 = r - a * d2;
            const uint32_t i0 = a / d1, i1 = a - i0 * d1;
            const uint8_t *sr = (const uint8_t *)(sbase + (size_t)r * d3);
            uint8_t *dr = (uint8_t *)(dbase + i0 * ost[0] + i1 * ost[1] + i2 * ost[2]);
            size_t k = 0u;
            for (; k + 128u <= row_bytes; k += 128u) *(HVX_UVector *)(dr + k) = *(const HVX_UVector *)(sr + k);
            if (k < row_bytes) __builtin_memcpy(dr + k, sr + k, row_bytes - k);
        }
        return;
    }

    /* Fast Path 2: 2D matrix transpose [S, R, C] -> [S, C, R] in fp16 via 4-thread HVX 64x32 vshuff+vdeal */
    uint32_t slices = 0u, R2 = 0u, C2 = 0u;
    if (is_f16) {
        if (p->perm[0] == 0u && p->perm[1] == 1u && p->perm[2] == 3u && p->perm[3] == 2u) {
            slices = d0 * d1; R2 = d2; C2 = d3;
        } else if (d2 == 1u && p->perm[0] == 0u && p->perm[1] == 2u && p->perm[2] == 3u && p->perm[3] == 1u) {
            slices = d0; R2 = d1; C2 = d3;
        } else if (d1 == 1u && p->perm[0] == 0u && p->perm[1] == 3u && p->perm[2] == 1u && p->perm[3] == 2u) {
            slices = d0; R2 = d2; C2 = d3;
        }
    }
    if (slices > 0u) {
        const uint32_t n_rb = (R2 + 63u) >> 6;
        const uint32_t n_cb = (C2 + 31u) >> 5;
        const uint32_t tot_blk = slices * n_rb * n_cb;
        const HVX_Vector vzero = Q6_V_vzero();
        const __fp16 *sbase = (const __fp16 *)p->ti->ptr;
        __fp16 *dbase = (__fp16 *)p->to->ptr;
        for (uint32_t blk = tid; blk < tot_blk; blk += nt) {
            const uint32_t s = blk / (n_rb * n_cb);
            const uint32_t rem = blk - s * (n_rb * n_cb);
            const uint32_t rb = rem / n_cb, cb = rem - rb * n_cb;
            const uint32_t r0 = rb * 64u, c0 = cb * 32u;
            const uint32_t r_cur = (R2 - r0 < 64u) ? (R2 - r0) : 64u;
            const uint32_t c_cur = (C2 - c0 < 32u) ? (C2 - c0) : 32u;
            const __fp16 *sptr = sbase + (size_t)s * R2 * C2 + (size_t)r0 * C2 + c0;
            __fp16 *dptr = dbase + (size_t)s * C2 * R2 + (size_t)c0 * R2 + r0;

            HVX_Vector t0[16], t1[16];
            const uint32_t r0_cur = (r_cur > 32u) ? 32u : r_cur;
            const uint32_t r1_cur = (r_cur > 32u) ? (r_cur - 32u) : 0u;
            hmx_trans_32x64_pair(t0, NULL, sptr, C2, r0_cur, c_cur);
            if (r1_cur > 0u) {
                hmx_trans_32x64_pair(t1, NULL, sptr + (size_t)32u * C2, C2, r1_cur, c_cur);
            } else {
                for (uint32_t k = 0u; k < 16u; ++k) t1[k] = vzero;
            }
            for (uint32_t rp = 0u; rp < 16u && 2u * rp < c_cur; ++rp) {
                const HVX_VectorPair d = Q6_W_vdeal_VVR(t1[rp], t0[rp], -2);
                const HVX_Vector ro0 = Q6_V_lo_W(d);
                const HVX_Vector ro1 = Q6_V_hi_W(d);
                __fp16 *dr0 = dptr + (size_t)(2u * rp) * R2;
                if (r_cur == 64u) hvx_storeu_f16_unaligned(dr0, ro0);
                else x1e_hvx_store_part_f16(dr0, ro0, r_cur);
                if (2u * rp + 1u < c_cur) {
                    __fp16 *dr1 = dr0 + R2;
                    if (r_cur == 64u) hvx_storeu_f16_unaligned(dr1, ro1);
                    else x1e_hvx_store_part_f16(dr1, ro1, r_cur);
                }
            }
        }
        return;
    }

    const uint32_t outer = d0 * d1;
    const uint32_t chunk = (outer + nt - 1u) / nt;
    const uint32_t a0 = tid * chunk;
    const uint32_t a1 = (a0 + chunk < outer) ? (a0 + chunk) : outer;
    for (uint32_t a = a0; a < a1; ++a) {
        const uint32_t i0 = a / d1, i1 = a - i0 * d1;
        uint32_t si = a * d2 * d3;
        const uint32_t db = i0 * ost[0] + i1 * ost[1];
        for (uint32_t i2 = 0u; i2 < d2; ++i2) {
            uint32_t di = db + i2 * ost[2];
            if (is_f16) {
                const uint16_t *s16 = (const uint16_t *)p->ti->ptr + si;
                uint16_t *d16 = (uint16_t *)p->to->ptr + di;
                for (uint32_t i3 = 0u; i3 < d3; ++i3) d16[(size_t)i3 * ost[3]] = s16[i3];
                si += d3;
                continue;
            }
            for (uint32_t i3 = 0u; i3 < d3; ++i3, ++si, di += ost[3]) x1e_copy_elem(p->to, di, p->ti, si);
        }
    }
}

static uint16_t g_u8_to_f16[256];
static uint32_t g_u8_to_f16_ready;

static x1e_gtensor_resolved_t g_exec_rt[4096];
static uint8_t g_exec_written[4096];

typedef struct {
    const uint8_t *src;
    uint16_t      *dst16;
    uint32_t       H, W, bpr;
} x1e_bgra2nchw_ctx_t;

static void x1e_bgra2nchw_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_bgra2nchw_ctx_t *p = (const x1e_bgra2nchw_ctx_t *)vctx;
    const uint32_t H = p->H, W = p->W, bpr = p->bpr;
    const size_t HW = (size_t)H * W;
    const uint32_t chunk = (H + nt - 1u) / nt;
    const uint32_t y0 = tid * chunk;
    const uint32_t y1 = (y0 + chunk < H) ? (y0 + chunk) : H;
    const HVX_Vector vmask = Q6_V_vsplat_R(0x00FF00FFu);

    for (uint32_t y = y0; y < y1; ++y) {
        const uint8_t *row = p->src + (size_t)y * bpr;
        const size_t yoff = (size_t)y * W;
        uint32_t x = 0u;
        for (; x + 64u <= W; x += 64u) {
            HVX_Vector v0 = *(const HVX_UVector *)(row + (size_t)x * 4u);
            HVX_Vector v1 = *(const HVX_UVector *)(row + (size_t)x * 4u + 128u);
            HVX_VectorPair d = Q6_W_vdeal_VVR(v1, v0, -2);
            HVX_Vector bg = Q6_V_lo_W(d);
            HVX_Vector ra = Q6_V_hi_W(d);
            HVX_Vector b_u16 = Q6_V_vand_VV(bg, vmask);
            HVX_Vector g_u16 = Q6_Vuh_vlsr_VuhR(bg, 8);
            HVX_Vector r_u16 = Q6_V_vand_VV(ra, vmask);
            HVX_Vector a_u16 = Q6_Vuh_vlsr_VuhR(ra, 8);
            HVX_Vector b_f16 = Q6_Vhf_equals_Vh(b_u16);
            HVX_Vector g_f16 = Q6_Vhf_equals_Vh(g_u16);
            HVX_Vector r_f16 = Q6_Vhf_equals_Vh(r_u16);
            HVX_Vector a_f16 = Q6_Vhf_equals_Vh(a_u16);
            const size_t px = yoff + x;
            hvx_storeu_f16_unaligned((__fp16 *)(p->dst16 + 0u * HW + px), b_f16);
            hvx_storeu_f16_unaligned((__fp16 *)(p->dst16 + 1u * HW + px), g_f16);
            hvx_storeu_f16_unaligned((__fp16 *)(p->dst16 + 2u * HW + px), r_f16);
            hvx_storeu_f16_unaligned((__fp16 *)(p->dst16 + 3u * HW + px), a_f16);
        }
        for (; x < W; ++x) {
            const size_t px = yoff + x;
            const uint8_t *q = row + (size_t)x * 4u;
            p->dst16[0u * HW + px] = g_u8_to_f16[q[0]];
            p->dst16[1u * HW + px] = g_u8_to_f16[q[1]];
            p->dst16[2u * HW + px] = g_u8_to_f16[q[2]];
            p->dst16[3u * HW + px] = g_u8_to_f16[q[3]];
        }
    }
}

static __attribute__((noinline)) void x1e_op_bgra8_to_nchw_f16(const x1e_npu_graph_op_t *op,
                                                                 const x1e_gtensor_resolved_t *ti,
                                                                 uint32_t ti_buf_len,
                                                                 const x1e_gtensor_resolved_t *to,
                                                                 x1e_pool_run_fn_t pool_run_fn) {
    const uint32_t H = op->p[0], W = op->p[1];
    uint32_t bpr = op->p[2];
    const uint32_t raw_bpr = W * 4u;
    if (bpr == 0u && H > 0u && W > 0u) {
        const uint32_t row_align64 = (raw_bpr + 63u) & ~63u;
        if (raw_bpr != row_align64 && ti_buf_len >= (size_t)H * row_align64) bpr = row_align64;
        else bpr = raw_bpr;
    }
    if (bpr < raw_bpr || H == 0u || W == 0u) return;
    if (ti_buf_len < (size_t)(H - 1u) * bpr + raw_bpr) return;
    if (to->byte_size < (size_t)4u * H * W * 2u) return;
    const uint8_t *src = (const uint8_t *)ti->ptr;
    uint16_t *dst16 = (uint16_t *)to->ptr;
    if (!g_u8_to_f16_ready) {
        for (uint32_t i = 0u; i < 256u; ++i) g_u8_to_f16[i] = x1e_f2h((float)i);
        g_u8_to_f16_ready = 1u;
    }
    x1e_bgra2nchw_ctx_t ctx = { src, dst16, H, W, bpr };
    pool_run_fn((H >= 8u) ? 4u : 1u, x1e_bgra2nchw_worker, &ctx);
}

/* 4-thread HVX Wqf32 1D depthwise conv (KH=1, H_in=1, H_out=1, groups=C_in=C_out, sw=1) */
typedef struct {
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16       *out;
    uint32_t      Nb, C, Wi, Wo, KW, KW_stride, pw, act;
} x1e_dwconv1d_ctx_t;

static void x1e_dwconv1d_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_dwconv1d_ctx_t *p = (const x1e_dwconv1d_ctx_t *)vctx;
    const uint32_t items = p->Nb * p->C;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t it0 = tid * chunk;
    const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
    const HVX_Vector v1 = Q6_V_vsplat_R(0x3C003C00u);
    const HVX_Vector vzero = Q6_V_vzero();
    for (uint32_t it = it0; it < it1; ++it) {
        const uint32_t nb = it / p->C, c = it - nb * p->C;
        const __fp16 *xrow = p->in + ((size_t)nb * p->C + c) * p->Wi;
        __fp16 *orow = p->out + ((size_t)nb * p->C + c) * p->Wo;
        const __fp16 *wrow = p->wt + (size_t)c * p->KW_stride;
        HVX_Vector b_lo = vzero, b_hi = vzero;
        if (p->bias) {
            uint16_t bu;
            __builtin_memcpy(&bu, &p->bias[c], 2u);
            HVX_Vector vb = Q6_V_vsplat_R(((uint32_t)bu << 16) | bu);
            HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vb, v1);
            b_lo = Q6_V_lo_W(bp);
            b_hi = Q6_V_hi_W(bp);
        }
        const uint32_t use_lbuf = (p->Wi + 2u * p->pw + 128u <= 1024u && p->KW <= 65u) ? 1u : 0u;
        __fp16 lbuf[1024] __attribute__((aligned(128)));
        if (use_lbuf) {
            const uint32_t zpre = (p->pw + 63u) & ~63u;
            for (uint32_t z = 0u; z < zpre; z += 64u) *(HVX_Vector *)(lbuf + z) = vzero;
            __builtin_memcpy(lbuf + p->pw, xrow, (size_t)p->Wi * 2u);
            const uint32_t tail_s = p->pw + p->Wi;
            const uint32_t tail_e = (tail_s + 128u + 63u) & ~63u;
            for (uint32_t z = tail_s & ~63u; z < tail_e; z += 64u) {
                if (z >= tail_s) {
                    *(HVX_Vector *)(lbuf + z) = vzero;
                } else {
                    for (uint32_t i = tail_s; i < z + 64u; ++i) lbuf[i] = (__fp16)0.0f;
                }
            }
        }
        for (uint32_t ow = 0u; ow < p->Wo; ow += 64u) {
            const uint32_t n = (p->Wo - ow < 64u) ? (p->Wo - ow) : 64u;
            HVX_Vector alo = b_lo, ahi = b_hi;
            if (use_lbuf) {
                const HVX_Vector x0 = *(const HVX_UVector *)(lbuf + ow);
                const HVX_Vector x1 = *(const HVX_UVector *)(lbuf + ow + 64u);
                for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                    uint16_t wu;
                    __builtin_memcpy(&wu, &wrow[kw], 2u);
                    if (wu == 0u) continue;
                    const HVX_Vector vw = Q6_V_vsplat_R(((uint32_t)wu << 16) | wu);
                    const HVX_Vector vx = (kw == 0u) ? x0 : ((kw == 64u) ? x1 : Q6_V_valign_VVR(x1, x0, kw * 2u));
                    const HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vx, vw);
                    alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(pr));
                    ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(pr));
                }
            } else {
                for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                    uint16_t wu;
                    __builtin_memcpy(&wu, &wrow[kw], 2u);
                    if (wu == 0u) continue;
                    const HVX_Vector vw = Q6_V_vsplat_R(((uint32_t)wu << 16) | wu);
                    const int32_t iw0 = (int32_t)ow + (int32_t)kw - (int32_t)p->pw;
                    HVX_Vector vx;
                    if (iw0 >= 0 && (uint32_t)iw0 + n <= p->Wi) {
                        vx = (n == 64u) ? *(const HVX_UVector *)(xrow + iw0)
                                        : x1e_hvx_load_part_f16(xrow + iw0, n);
                    } else {
                        __fp16 tmp[64] __attribute__((aligned(128)));
                        for (uint32_t i = 0u; i < n; ++i) {
                            const int32_t iw = iw0 + (int32_t)i;
                            tmp[i] = (iw >= 0 && (uint32_t)iw < p->Wi) ? xrow[iw] : (__fp16)0.0f;
                        }
                        vx = *(const HVX_Vector *)tmp;
                    }
                    const HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vx, vw);
                    alo = Q6_Vqf32_vadd_Vqf32Vqf32(alo, Q6_V_lo_W(pr));
                    ahi = Q6_Vqf32_vadd_Vqf32Vqf32(ahi, Q6_V_hi_W(pr));
                }
            }
            HVX_Vector res = qf32_even_odd_to_f16(alo, ahi);
            if (p->act != X1E_NPU_ACT_NONE) res = hmx_vec_add_bias_act_f16_n(res, vzero, 0u, p->act, n);
            if (n == 64u) hvx_storeu_f16_unaligned(orow + ow, res);
            else x1e_hvx_store_part_f16(orow + ow, res, n);
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_bin_ew_scalar(
    const x1e_npu_graph_op_t *op, const x1e_gtensor_resolved_t *ta,
    const x1e_gtensor_resolved_t *tb, const x1e_gtensor_resolved_t *to,
    uint32_t bin_op, uint32_t elms_o, uint32_t elms_b, uint32_t bcast_mode) {
    if (bcast_mode == 4u) {
        uint32_t od[4], sa[4], sb[4];
        for (int k = 0; k < 4; ++k) od[k] = to->dims[k] ? to->dims[k] : 1u;
        x1e_bcast_st4(ta->dims, od, sa);
        x1e_bcast_st4(tb->dims, od, sb);
        uint32_t oi = 0u;
        for (uint32_t o0 = 0u; o0 < od[0]; ++o0)
            for (uint32_t o1 = 0u; o1 < od[1]; ++o1)
                for (uint32_t o2 = 0u; o2 < od[2]; ++o2)
                    for (uint32_t o3 = 0u; o3 < od[3]; ++o3) {
                        uint32_t ia = o0 * sa[0] + o1 * sa[1] + o2 * sa[2] + o3 * sa[3];
                        uint32_t ib = o0 * sb[0] + o1 * sb[1] + o2 * sb[2] + o3 * sb[3];
                        float a = x1e_read_val(ta, ia), b = x1e_read_val(tb, ib), r = 0.0f;
                        switch (bin_op) {
                        case X1E_NPU_BIN_ADD: r = a + b; break;
                        case X1E_NPU_BIN_SUB: r = a - b; break;
                        case X1E_NPU_BIN_MUL: r = a * b; break;
                        case X1E_NPU_BIN_DIV: r = (b != 0.0f) ? (a / b) : 0.0f; break;
                        case X1E_NPU_BIN_MIN: r = (a < b) ? a : b; break;
                        case X1E_NPU_BIN_MAX: r = (a > b) ? a : b; break;
                        }
                        x1e_write_val(to, oi++, x1e_apply_act(r, op->act));
                    }
        return;
    }
    const uint32_t C = op->p[2] ? op->p[2] : 1u, HW = op->p[3] ? op->p[3] : 1u;
    for (uint32_t i = 0u; i < elms_o; ++i) {
        uint32_t bi = i;
        if (bcast_mode == 1u) bi = 0u;
        else if (bcast_mode == 2u) bi = (i / HW) % C;
        else if (bcast_mode == 3u) bi = i % C;
        else if (elms_b > 0u) bi = i % elms_b;
        float a = x1e_read_val(ta, i), b = x1e_read_val(tb, bi), r = 0.0f;
        switch (bin_op) {
        case X1E_NPU_BIN_ADD: r = a + b; break;
        case X1E_NPU_BIN_SUB: r = a - b; break;
        case X1E_NPU_BIN_MUL: r = a * b; break;
        case X1E_NPU_BIN_DIV: r = (b != 0.0f) ? (a / b) : 0.0f; break;
        case X1E_NPU_BIN_MIN: r = (a < b) ? a : b; break;
        case X1E_NPU_BIN_MAX: r = (a > b) ? a : b; break;
        }
        x1e_write_val(to, i, x1e_apply_act(r, op->act));
    }
}

static __attribute__((noinline, minsize)) void x1e_op_norm_scalar(
    const x1e_npu_graph_op_t *op, const x1e_gtensor_resolved_t *rt, uint32_t n_tensors,
    const x1e_gtensor_resolved_t *ti, const x1e_gtensor_resolved_t *to,
    uint32_t norm_kind, float eps, uint32_t D, uint32_t R) {
    if (norm_kind == X1E_NPU_NORM_BATCH) {
        const x1e_gtensor_resolved_t *tg = &rt[op->in[1]];
        const x1e_gtensor_resolved_t *tb = (op->n_inputs >= 3u) ? &rt[op->in[2]] : NULL;
        const uint32_t Nb = op->p[2] ? op->p[2] : 1u, C = op->p[3] ? op->p[3] : 1u, HW = op->p[4] ? op->p[4] : 1u;
        const uint32_t nhwc = (op->flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u;
        for (uint32_t n = 0u; n < Nb; ++n) {
            if (!nhwc) {
                for (uint32_t c = 0u; c < C; ++c) {
                    float g = x1e_read_val(tg, c), b = tb ? x1e_read_val(tb, c) : 0.0f;
                    size_t off = ((size_t)n * C + c) * HW;
                    for (uint32_t k = 0u; k < HW; ++k)
                        x1e_write_val(to, off + k, x1e_apply_act(x1e_read_val(ti, off + k) * g + b, op->act));
                }
            } else {
                for (uint32_t k = 0u; k < HW; ++k) {
                    size_t off = ((size_t)n * HW + k) * C;
                    for (uint32_t c = 0u; c < C; ++c) {
                        float g = x1e_read_val(tg, c), b = tb ? x1e_read_val(tb, c) : 0.0f;
                        x1e_write_val(to, off + c, x1e_apply_act(x1e_read_val(ti, off + c) * g + b, op->act));
                    }
                }
            }
        }
        return;
    }
    const x1e_gtensor_resolved_t *tg = (op->n_inputs >= 2u && op->in[1] < n_tensors) ? &rt[op->in[1]] : NULL;
    const x1e_gtensor_resolved_t *tb = (op->n_inputs >= 3u && op->in[2] < n_tensors) ? &rt[op->in[2]] : NULL;
    for (uint32_t r = 0u; r < R; ++r) {
        const uint32_t base = r * D;
        float mean = 0.0f;
        if (norm_kind == X1E_NPU_NORM_LAYER) {
            for (uint32_t d = 0u; d < D; ++d) mean += x1e_read_val(ti, base + d);
            mean /= (float)D;
        }
        float var = 0.0f;
        for (uint32_t d = 0u; d < D; ++d) {
            float diff = x1e_read_val(ti, base + d) - mean;
            var += diff * diff;
        }
        float inv_std = 1.0f / x1e_fast_sqrtf(var / (float)D + eps);
        for (uint32_t d = 0u; d < D; ++d) {
            float v = (x1e_read_val(ti, base + d) - mean) * inv_std;
            if (tg) v *= x1e_read_val(tg, d);
            if (tb) v += x1e_read_val(tb, d);
            x1e_write_val(to, base + d, x1e_apply_act(v, op->act));
        }
    }
}

typedef struct {
    uint8_t *dst;
    const uint8_t *src;
    uint32_t outer;
    uint32_t ck_inner_bytes;
    uint32_t tot_c_inner_bytes;
    uint32_t c_off_inner_bytes;
} x1e_concat_outer_ctx_t;

static void x1e_concat_outer_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_concat_outer_ctx_t *c = (const x1e_concat_outer_ctx_t *)vctx;
    const uint32_t chunk = (c->outer + nt - 1u) / nt;
    const uint32_t o0 = tid * chunk;
    const uint32_t o1 = (o0 + chunk < c->outer) ? (o0 + chunk) : c->outer;
    const size_t sstride = c->ck_inner_bytes;
    const size_t dstride = c->tot_c_inner_bytes;
    const uint8_t *sp = c->src + (size_t)o0 * sstride;
    uint8_t *dp = c->dst + (size_t)o0 * dstride + c->c_off_inner_bytes;
    if (sstride == 2u) {
        for (uint32_t o = o0; o < o1; ++o) {
            *(uint16_t *)dp = *(const uint16_t *)sp;
            sp += 2u;
            dp += dstride;
        }
    } else if (sstride == 4u) {
        for (uint32_t o = o0; o < o1; ++o) {
            *(uint32_t *)dp = *(const uint32_t *)sp;
            sp += 4u;
            dp += dstride;
        }
    } else {
        for (uint32_t o = o0; o < o1; ++o) {
            __builtin_memcpy(dp, sp, sstride);
            sp += sstride;
            dp += dstride;
        }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_pool_scalar(
    const x1e_npu_graph_op_t *op, const x1e_gtensor_resolved_t *ti, const x1e_gtensor_resolved_t *to,
    uint32_t ptype, uint32_t Nb, uint32_t C, uint32_t Hi, uint32_t Wi, uint32_t sh, uint32_t sw,
    uint32_t ph, uint32_t pw, uint32_t Ho, uint32_t Wo, uint32_t nhwc, uint32_t kH, uint32_t kW) {
    for (uint32_t n = 0u; n < Nb; ++n) {
        for (uint32_t c = 0u; c < C; ++c) {
            for (uint32_t oh = 0u; oh < Ho; ++oh) {
                for (uint32_t ow = 0u; ow < Wo; ++ow) {
                    float acc = (ptype == X1E_NPU_POOL_MAX) ? -65504.0f : 0.0f;
                    uint32_t cnt = 0u;
                    for (uint32_t kh = 0u; kh < kH; ++kh) {
                        int32_t ih = (int32_t)(oh * sh + kh) - (int32_t)((ptype == X1E_NPU_POOL_GLOBAL_AVG) ? 0u : ph);
                        if (ih < 0 || (uint32_t)ih >= Hi) continue;
                        for (uint32_t kw = 0u; kw < kW; ++kw) {
                            int32_t iw = (int32_t)(ow * sw + kw) - (int32_t)((ptype == X1E_NPU_POOL_GLOBAL_AVG) ? 0u : pw);
                            if (iw < 0 || (uint32_t)iw >= Wi) continue;
                            uint32_t idx = nhwc ? (((n * Hi + (uint32_t)ih) * Wi + (uint32_t)iw) * C + c)
                                                : (((n * C + c) * Hi + (uint32_t)ih) * Wi + (uint32_t)iw);
                            float v = x1e_read_val(ti, idx);
                            if (ptype == X1E_NPU_POOL_MAX) { if (v > acc) acc = v; }
                            else { acc += v; }
                            cnt++;
                        }
                    }
                    if (ptype != X1E_NPU_POOL_MAX && cnt > 0u) acc /= (float)cnt;
                    uint32_t oidx = nhwc ? (((n * Ho + oh) * Wo + ow) * C + c)
                                         : (((n * C + c) * Ho + oh) * Wo + ow);
                    x1e_write_val(to, oidx, x1e_apply_act(acc, op->act));
                }
            }
        }
    }
}

typedef struct {
    const uint16_t *in;
    uint16_t *out;
    uint32_t planes, Hi, Wi, Ho, Wo, align_corners;
} x1e_rsz_bilin_ctx_t;

static void x1e_rsz_bilin_f16_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_rsz_bilin_ctx_t *p = (const x1e_rsz_bilin_ctx_t *)vctx;
    const uint32_t Hi = p->Hi, Wi = p->Wi, Ho = p->Ho, Wo = p->Wo;
    uint16_t x0[1024], x1[1024];
    float dx[1024];
    const float sx = (p->align_corners && Wo > 1u) ? ((float)(Wi - 1u) / (float)(Wo - 1u)) : ((float)Wi / (float)Wo);
    const float sy = (p->align_corners && Ho > 1u) ? ((float)(Hi - 1u) / (float)(Ho - 1u)) : ((float)Hi / (float)Ho);
    for (uint32_t ow = 0u; ow < Wo; ++ow) {
        float fx = (p->align_corners && Wo > 1u) ? ((float)ow * sx) : (((float)ow + 0.5f) * sx - 0.5f);
        if (fx < 0.0f) fx = 0.0f;
        if (fx > (float)(Wi - 1u)) fx = (float)(Wi - 1u);
        uint32_t ix0 = (uint32_t)fx;
        x0[ow] = (uint16_t)ix0;
        x1[ow] = (uint16_t)((ix0 + 1u < Wi) ? (ix0 + 1u) : ix0);
        dx[ow] = fx - (float)ix0;
    }
    const uint32_t items = p->planes * Ho;
    const uint32_t chunk = (items + nt - 1u) / nt;
    const uint32_t it0 = tid * chunk;
    const uint32_t it1 = (it0 + chunk < items) ? (it0 + chunk) : items;
    if (it0 >= it1) return;
    uint32_t pl = it0 / Ho, oh = it0 - pl * Ho;
    for (uint32_t it = it0; it < it1; ++it) {
        float fy = (p->align_corners && Ho > 1u) ? ((float)oh * sy) : (((float)oh + 0.5f) * sy - 0.5f);
        if (fy < 0.0f) fy = 0.0f;
        if (fy > (float)(Hi - 1u)) fy = (float)(Hi - 1u);
        uint32_t y0 = (uint32_t)fy, y1 = (y0 + 1u < Hi) ? (y0 + 1u) : y0;
        float dy = fy - (float)y0;
        const uint16_t *r0 = p->in + ((size_t)pl * Hi + y0) * Wi;
        const uint16_t *r1 = p->in + ((size_t)pl * Hi + y1) * Wi;
        uint16_t *dr = p->out + ((size_t)pl * Ho + oh) * Wo;
        for (uint32_t ow = 0u; ow < Wo; ++ow) {
            uint32_t ix0 = x0[ow], ix1 = x1[ow];
            float d = dx[ow];
            float v00 = x1e_h2f(r0[ix0]), v01 = x1e_h2f(r0[ix1]);
            float v10 = x1e_h2f(r1[ix0]), v11 = x1e_h2f(r1[ix1]);
            float t0 = v00 + d * (v01 - v00);
            float t1 = v10 + d * (v11 - v10);
            dr[ow] = x1e_f2h(t0 + dy * (t1 - t0));
        }
        if (++oh == Ho) { oh = 0u; ++pl; }
    }
}

static __attribute__((noinline, minsize)) void x1e_op_resize_scalar(
    const x1e_gtensor_resolved_t *ti, const x1e_gtensor_resolved_t *to,
    uint32_t mode, uint32_t Nb, uint32_t C, uint32_t Hi, uint32_t Wi,
    uint32_t Ho, uint32_t Wo, uint32_t nhwc, uint32_t align_corners) {
    for (uint32_t oh = 0u; oh < Ho; ++oh) {
        float fy = align_corners && Ho > 1u ? ((float)oh * (float)(Hi - 1u) / (float)(Ho - 1u))
                 : (mode == 1u)             ? ((float)oh * (float)Hi / (float)Ho)
                                            : (((float)oh + 0.5f) * (float)Hi / (float)Ho - 0.5f);
        if (mode == 1u) { /* nearest */
            uint32_t sy = (uint32_t)(fy + 0.0f);
            if (sy >= Hi) sy = Hi - 1u;
            for (uint32_t ow = 0u; ow < Wo; ++ow) {
                uint32_t sx = (uint32_t)((float)ow * (float)Wi / (float)Wo);
                if (sx >= Wi) sx = Wi - 1u;
                for (uint32_t n = 0u; n < Nb; ++n) {
                    for (uint32_t c = 0u; c < C; ++c) {
                        uint32_t si = nhwc ? (((n * Hi + sy) * Wi + sx) * C + c) : (((n * C + c) * Hi + sy) * Wi + sx);
                        uint32_t di = nhwc ? (((n * Ho + oh) * Wo + ow) * C + c) : (((n * C + c) * Ho + oh) * Wo + ow);
                        x1e_copy_elem(to, di, ti, si);
                    }
                }
            }
        } else { /* bilinear */
            if (fy < 0.0f) fy = 0.0f;
            if (fy > (float)(Hi - 1u)) fy = (float)(Hi - 1u);
            uint32_t y0 = (uint32_t)fy, y1 = (y0 + 1u < Hi) ? (y0 + 1u) : y0;
            float dy = fy - (float)y0;
            for (uint32_t ow = 0u; ow < Wo; ++ow) {
                float fx = align_corners && Wo > 1u ? ((float)ow * (float)(Wi - 1u) / (float)(Wo - 1u))
                                                    : (((float)ow + 0.5f) * (float)Wi / (float)Wo - 0.5f);
                if (fx < 0.0f) fx = 0.0f;
                if (fx > (float)(Wi - 1u)) fx = (float)(Wi - 1u);
                uint32_t x0 = (uint32_t)fx, x1 = (x0 + 1u < Wi) ? (x0 + 1u) : x0;
                float dx = fx - (float)x0;
                for (uint32_t n = 0u; n < Nb; ++n) {
                    for (uint32_t c = 0u; c < C; ++c) {
                        uint32_t i00 = nhwc ? (((n * Hi + y0) * Wi + x0) * C + c) : (((n * C + c) * Hi + y0) * Wi + x0);
                        uint32_t i01 = nhwc ? (((n * Hi + y0) * Wi + x1) * C + c) : (((n * C + c) * Hi + y0) * Wi + x1);
                        uint32_t i10 = nhwc ? (((n * Hi + y1) * Wi + x0) * C + c) : (((n * C + c) * Hi + y1) * Wi + x0);
                        uint32_t i11 = nhwc ? (((n * Hi + y1) * Wi + x1) * C + c) : (((n * C + c) * Hi + y1) * Wi + x1);
                        float v = (1.0f - dy) * ((1.0f - dx) * x1e_read_val(ti, i00) + dx * x1e_read_val(ti, i01))
                                + dy * ((1.0f - dx) * x1e_read_val(ti, i10) + dx * x1e_read_val(ti, i11));
                        uint32_t di = nhwc ? (((n * Ho + oh) * Wo + ow) * C + c) : (((n * C + c) * Ho + oh) * Wo + ow);
                        x1e_write_val(to, di, v);
                    }
                }
            }
        }
    }
}

static uint32_t g_exec_flush_bytes[4096];

typedef struct {
    uint8_t *dst;
    const uint8_t *src;
    uint32_t rows;
    uint32_t row_bytes;
    uint32_t src_stride;
    uint32_t dst_stride;
    uint32_t zero_tail;
} x1e_bpr64_rowcpy_ctx_t;

static __attribute__((noinline, minsize)) void x1e_bpr64_rowcpy_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const x1e_bpr64_rowcpy_ctx_t *c = (const x1e_bpr64_rowcpy_ctx_t *)vctx;
    const uint32_t chunk = (c->rows + nt - 1u) / nt;
    const uint32_t r0 = tid * chunk;
    const uint32_t r1 = (r0 + chunk < c->rows) ? (r0 + chunk) : c->rows;
    const uint32_t tail = (c->zero_tail && c->dst_stride > c->row_bytes) ? (c->dst_stride - c->row_bytes) : 0u;
    for (uint32_t r = r0; r < r1; ++r) {
        const uint8_t *sp = c->src + (size_t)r * c->src_stride;
        uint8_t *dp = c->dst + (size_t)r * c->dst_stride;
        __builtin_memcpy(dp, sp, c->row_bytes);
        if (tail) __builtin_memset(dp + c->row_bytes, 0, tail);
    }
}

static uint32_t g_x1e_prof_en = 0u;
static uint32_t g_x1e_prof_nops = 0u;
static uint32_t g_x1e_prof_total_us = 0u;
static uint32_t g_x1e_prof_op_us[1024];

/* Route-2 tiling: hand the op-local VTCM scratch to DWConv3 when its input lives outside VTCM.
 * NM: X1E_NPU_DW_STAGE_DISABLE at build time turns it off. */
static inline void x1e_dw_stage_setup(dwconv3_v2_ctx_t *d, uint8_t *vtcm_base, uint32_t vtcm_size, uint32_t scratch_cap) {
#ifndef X1E_NPU_DW_STAGE_DISABLE
    const uintptr_t a = (uintptr_t)d->in, lo = (uintptr_t)vtcm_base, hi = lo + vtcm_size;
    if (a >= lo && a < hi) return;
    d->stage = vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF;
    d->stage_bytes = scratch_cap;
#else
    (void)d; (void)vtcm_base; (void)vtcm_size; (void)scratch_cap;
#endif
}

/* ---- Route-2 cross-layer cascade: [1x1 PRE] -> DWCONV3 -> [1x1 POST], band by band in VTCM ----
 * Scratch layout: [GEMM sub-region (own 4 KB scale area + tiles)] [mid1 = PRE band] [mid2 = DW band] [DW stage x4].
 * PRE recomputes the 1-2 halo rows shared with the neighbour band. Numerics match the op-by-op path: the same
 * HMX GEMM (K in one chunk, per-row bias + act in the unpack) and the same DW kernel. Returns 0 = done,
 * 1 = not applicable (caller runs the ops one by one), < 0 = error. */
typedef struct {
    const __fp16 *w, *b;
    uint32_t Ci, Co, H, W, act, flags;
    uint16_t in, out;
} x1e_pw_desc_t;

static int x1e_pw_desc(const x1e_npu_graph_op_t *op, uint32_t n_tensors, const x1e_gtensor_resolved_t *rt, x1e_pw_desc_t *d) {
    if (op->opcode != X1E_NPU_GOP_CONV2D_F16 || op->n_inputs < 2u) return 0;
    if (op->in[0] >= n_tensors || op->in[1] >= n_tensors || op->out >= n_tensors) return 0;
    const uint32_t sh = op->p[7] ? op->p[7] : 1u, sw = op->p[8] ? op->p[8] : 1u, g = op->p[11] ? op->p[11] : 1u;
    if (op->p[0] != 1u || op->p[5] != 1u || op->p[6] != 1u || sh != 1u || sw != 1u || op->p[9] || op->p[10] || g != 1u) return 0;
    if (((uint32_t)op->flags & ~X1E_NPU_CONV_FLAG_A_PREPACKED) != 0u) return 0;
    if (rt[op->in[0]].dtype != X1E_NPU_DTYPE_FP16 || rt[op->out].dtype != X1E_NPU_DTYPE_FP16) return 0;
    if (rt[op->in[1]].dtype == X1E_NPU_DTYPE_HMX_F16_PREPACK || rt[op->in[1]].dtype == X1E_NPU_DTYPE_HMX_TILE_NC) return 0;
    d->Ci = op->p[1]; d->H = op->p[2]; d->W = op->p[3]; d->Co = op->p[4];
    if (!d->Ci || d->Ci > 2048u || !d->Co || !d->H || !d->W) return 0;
    if ((uint64_t)d->Co * d->H * d->W * 2u > rt[op->out].byte_size) return 0;
    d->act = op->act; d->flags = op->flags;
    d->w = (const __fp16 *)rt[op->in[1]].ptr;
    d->b = (op->n_inputs >= 3u && op->in[2] < n_tensors) ? (const __fp16 *)rt[op->in[2]].ptr : NULL;
    d->in = op->in[0]; d->out = op->out;
    return 1;
}

#ifndef X1E_CASCADE_GEMM
#define X1E_CASCADE_GEMM x1e_hmx_gemm_f16_core /* QEMU harness swaps in a scalar GEMM */
#endif
static __attribute__((noinline)) int x1e_exec_dw_cascade(const x1e_npu_graph_op_t *ops, uint32_t n_ops, uint32_t oi,
                                                         uint32_t n_tensors, const x1e_gtensor_resolved_t *rt,
                                                         uint8_t *vtcm_base, uint32_t scratch_cap,
                                                         x1e_pool_run_fn_t pool_run_fn, uint32_t *n_used,
                                                         uint32_t *phase_us /* [pre, dw, post] or NULL */) {
    const uint32_t kind = ops[oi].resv & 3u;
    const uint32_t has_pre = (kind & X1E_NPU_OP_RESV_CASCADE_PRE) ? 1u : 0u;
    const uint32_t has_post = (kind & X1E_NPU_OP_RESV_CASCADE_POST) ? 1u : 0u;
    const uint32_t n = 1u + has_pre + has_post;
    if (n < 2u || oi + n > n_ops) return 1;
    x1e_pw_desc_t pre, post;
    const x1e_npu_graph_op_t *dw = &ops[oi + has_pre];
    if (has_pre && !x1e_pw_desc(&ops[oi], n_tensors, rt, &pre)) return 1;
    if (has_post && !x1e_pw_desc(&ops[oi + has_pre + 1u], n_tensors, rt, &post)) return 1;
    if (dw->opcode != X1E_NPU_GOP_DWCONV3_F16 || dw->n_inputs < 2u || (dw->flags & X1E_NPU_FLAG_NHWC)) return 1;
    if (dw->in[0] >= n_tensors || dw->in[1] >= n_tensors || dw->out >= n_tensors) return 1;
    const uint32_t C = dw->p[0], H = dw->p[1], W = dw->p[2], s = dw->p[3] ? dw->p[3] : 1u, pad = dw->p[4];
    const uint32_t Ho = dw->p[5], Wo = dw->p[6];
    if ((dw->p[7] ? dw->p[7] : 1u) != 1u || C < 4u || !H || !W || !Ho || !Wo || pad > 1u || (s != 1u && s != 2u)) return 1;
    if ((Wo - 1u) * s + 2u > W + pad + 1u) return 1;
    if ((uint64_t)C * Ho * Wo * 2u > rt[dw->out].byte_size || (uint64_t)C * H * W * 2u > rt[dw->in[0]].byte_size) return 1;
    if (has_pre && (pre.out != dw->in[0] || pre.Co != C || pre.H != H || pre.W != W)) return 1;
    if (has_post && (post.in != dw->out || post.Ci != C || post.H != Ho || post.W != Wo)) return 1;

    /* scratch plan */
    uint8_t *sbase = vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF;
    const uint32_t g_cap = (has_pre || has_post) ? ((scratch_cap >= 2048u * 1024u) ? 1024u * 1024u : 640u * 1024u) : 0u;
    if (scratch_cap < g_cap + 192u * 1024u) return 1;
    const uint32_t free_cap = scratch_cap - g_cap;
    dwconv3_v2_ctx_t d = { C, H, W, s, pad, dw->act, Ho, Wo, 0u, 1u,
                           NULL, (const __fp16 *)rt[dw->in[1]].ptr,
                           (dw->n_inputs >= 3u && dw->in[2] < n_tensors) ? (const __fp16 *)rt[dw->in[2]].ptr : NULL, NULL };
    const uint32_t pitch = dw_stage_pitch(&d);
    uint32_t rb = (Ho < 64u) ? Ho : 64u, m1 = 0u, m2 = 0u, per = 0u;
    for (; rb >= 1u; --rb) {
        const uint32_t nr = (rb - 1u) * s + 3u;
        m1 = has_pre ? (((uint32_t)C * nr * W * 2u + 127u) & ~127u) : 0u;
        m2 = has_post ? (((uint32_t)C * rb * Wo * 2u + 127u) & ~127u) : 0u;
        per = (nr * pitch * 2u + 512u + 127u) & ~127u;
        if ((uint64_t)m1 + m2 + 4u * per <= free_cap) break;
    }
    if (rb == 0u) return 1;
    uint8_t *g_base = sbase;                       /* GEMM sees this as its vtcm_base */
    const uint32_t g_scratch = g_cap ? g_cap - X1E_VTCM_SCRATCH_BASE_OFF : 0u;
    __fp16 *mid1 = (__fp16 *)(sbase + g_cap);
    __fp16 *mid2 = (__fp16 *)(sbase + g_cap + m1);
    d.stage = sbase + g_cap + m1 + m2;
    d.stage_bytes = 4u * per;

    const __fp16 *x_pre = has_pre ? (const __fp16 *)rt[pre.in].ptr : NULL;
    const __fp16 *dw_in = (const __fp16 *)rt[dw->in[0]].ptr;
    __fp16 *dw_out = (__fp16 *)rt[dw->out].ptr;
    __fp16 *y = has_post ? (__fp16 *)rt[post.out].ptr : dw_out;
    const uintptr_t vlo = (uintptr_t)vtcm_base;
    const int dw_in_vtcm = ((uintptr_t)dw_in >= vlo && (uintptr_t)dw_in < vlo + 8u * 1024u * 1024u);

    /* phase timing for PROF_CTRL: elapsed time since the previous mark goes to phase k */
    uint64_t t_mark = phase_us ? HAP_perf_get_time_us() : 0ull;
#define X1E_CASC_T(k) do { if (phase_us) { const uint64_t t_now = HAP_perf_get_time_us(); \
        phase_us[(k)] += (uint32_t)(t_now - t_mark); t_mark = t_now; } } while (0)
    for (uint32_t oh_a = 0u; oh_a < Ho; oh_a += rb) {
        const uint32_t nb = (Ho - oh_a < rb) ? (Ho - oh_a) : rb;
        int32_t r_lo = (int32_t)(oh_a * s) - (int32_t)pad;
        int32_t r_hi = (int32_t)((oh_a + nb - 1u) * s) - (int32_t)pad + 3;
        if (r_lo < 0) r_lo = 0;
        if (r_hi > (int32_t)H) r_hi = (int32_t)H;
        if (r_hi <= r_lo) return -120;
        const uint32_t nrv = (uint32_t)(r_hi - r_lo);
        if (has_pre) {
            const uint32_t N = nrv * W;
            int rc = X1E_CASCADE_GEMM(g_base, g_scratch, pool_run_fn, C, N, pre.Ci,
                                           (pre.flags & X1E_NPU_CONV_FLAG_A_PREPACKED) | X1E_NPU_FLAG_WITH_ACT(pre.act),
                                           pre.w, x_pre + (size_t)r_lo * W, pre.b, 1u, mid1, 1u, N, H * W, N);
            if (rc != 0) return rc;
            d.in = mid1; d.in_ch_stride = N; d.row_base = r_lo; d.no_pf = 1u;
            X1E_CASC_T(0);
        } else {
            d.in = dw_in; d.in_ch_stride = H * W; d.row_base = 0; d.no_pf = dw_in_vtcm ? 1u : 0u;
        }
        d.oh_a = oh_a; d.oh_b = oh_a + nb; d.band_rows = nb;
        if (has_post) { d.out = mid2; d.out_ch_stride = nb * Wo; }
        else { d.out = y + (size_t)oh_a * Wo; d.out_ch_stride = Ho * Wo; }
        pool_run_fn(4u, dwconv3_window_worker, &d);
        X1E_CASC_T(1);
        if (has_post) {
            const uint32_t N = nb * Wo;
            int rc = X1E_CASCADE_GEMM(g_base, g_scratch, pool_run_fn, post.Co, N, C,
                                           (post.flags & X1E_NPU_CONV_FLAG_A_PREPACKED) | X1E_NPU_FLAG_WITH_ACT(post.act),
                                           post.w, mid2, post.b, 1u, y + (size_t)oh_a * Wo, 1u, N, N, Ho * Wo);
            if (rc != 0) return rc;
            X1E_CASC_T(2);
        }
    }
#undef X1E_CASC_T
    *n_used = n;
    return 0;
}

static __attribute__((noinline, minsize)) int x1e_exec_graph(uint8_t *vtcm_base, uint32_t vtcm_size, x1e_pool_run_fn_t pool_run_fn,
                                 const uint8_t *plan_bytes, uint32_t plan_len,
                                 dsp_remote_arg_t *pra, uint32_t total_buf_args) {
    if (!plan_bytes || plan_len < sizeof(x1e_npu_graph_hdr_t)) return -1;
    const x1e_npu_graph_hdr_t *hdr = (const x1e_npu_graph_hdr_t *)plan_bytes;
    if (hdr->magic != X1E_NPU_GRAPH_MAGIC || hdr->n_tensors > 4096u || hdr->n_ops > 4096u) return -2;
    const size_t need_plan = sizeof(x1e_npu_graph_hdr_t)
                           + (size_t)hdr->n_tensors * sizeof(x1e_npu_graph_tensor_t)
                           + (size_t)hdr->n_ops * sizeof(x1e_npu_graph_op_t);
    if (plan_len < need_plan) return -3;
    if (!vtcm_base || vtcm_size <= X1E_VTCM_ARENA_BASE_OFF) return -4;

    const uint32_t arena_aligned = (hdr->arena_bytes + 4095u) & ~4095u;
    if (vtcm_size <= X1E_VTCM_SCRATCH_BASE_OFF + arena_aligned + 256u * 1024u) return -5;
    const uint32_t scratch_cap = vtcm_size - X1E_VTCM_SCRATCH_BASE_OFF - arena_aligned;
    uint8_t *arena_base = vtcm_base + vtcm_size - arena_aligned;
    const uint32_t arena_cap = arena_aligned;

    const x1e_npu_graph_tensor_t *ts = (const x1e_npu_graph_tensor_t *)(plan_bytes + sizeof(x1e_npu_graph_hdr_t));
    const x1e_npu_graph_op_t *ops = (const x1e_npu_graph_op_t *)(ts + hdr->n_tensors);

    x1e_gtensor_resolved_t *rt = g_exec_rt;
    for (uint32_t i = 0u; i < hdr->n_tensors; ++i) {
        rt[i].loc = ts[i].loc;
        rt[i].dtype = ts[i].dtype;
        rt[i].byte_size = ts[i].byte_size;
        for (int d = 0; d < 4; ++d) rt[i].dims[d] = ts[i].dims[d];
        if (ts[i].loc == X1E_NPU_TLOC_VTCM_ARENA) {
            if ((uint64_t)ts[i].byte_offset + ts[i].byte_size > arena_cap) return -6;
            rt[i].ptr = arena_base + ts[i].byte_offset;
        } else {
            if (ts[i].ext_idx == 0u || ts[i].ext_idx >= total_buf_args) return -7;
            if ((uint64_t)ts[i].byte_offset + ts[i].byte_size > pra[ts[i].ext_idx].buf.nLen) return -8;
            rt[i].ptr = (uint8_t *)pra[ts[i].ext_idx].buf.pv + ts[i].byte_offset;
        }
    }

    uint8_t *is_written = g_exec_written;
    __builtin_memset(is_written, 0, hdr->n_tensors);
    __builtin_memset(g_exec_flush_bytes, 0, hdr->n_tensors * sizeof(uint32_t));

    /* Optional per-op profiling: hdr->flags bit0 + hdr->reserved[0] = 8B-aligned offset of u64[n_ops+1] in plan */
    uint64_t *prof = NULL;
    if ((hdr->flags & X1E_NPU_GRAPH_FLAG_PROFILE) && hdr->reserved[0] && (hdr->reserved[0] & 7u) == 0u &&
        (uint64_t)hdr->reserved[0] + 8ull * (hdr->n_ops + 1u) <= plan_len) {
        prof = (uint64_t *)(uintptr_t)(plan_bytes + hdr->reserved[0]);
    }

    g_x1e_phase_on = 0u;
    if (prof && (uint64_t)hdr->reserved[0] + 8ull * (hdr->n_ops + 9u) <= plan_len) {
        g_x1e_phase_on = 1u;
        for (int k = 0; k < 8; ++k) g_x1e_phase[k] = 0u;
    }

    const int graph_hmx_mlrc = x1e_hmx_hw_lock_scoped();
    g_x1e_hmx_held = (graph_hmx_mlrc == 0) ? 1u : 0u;
    int exec_rc = 0;

    const uint32_t prof_on = g_x1e_prof_en;
    const uint64_t t_graph0 = prof_on ? HAP_perf_get_time_us() : 0ull;
    if (prof_on) g_x1e_prof_nops = (hdr->n_ops <= 1024u) ? hdr->n_ops : 1024u;

    for (uint32_t oi = 0u; oi < hdr->n_ops; ++oi) {
        const x1e_npu_graph_op_t *op = &ops[oi];
        if (prof) prof[oi] = read_pcycles();
        const uint64_t t_op0 = prof_on ? HAP_perf_get_time_us() : 0ull;
        if (op->out >= hdr->n_tensors) { exec_rc = -9; goto out_unlock; }
#ifndef X1E_NPU_CASCADE_DISABLE
        if ((op->resv & X1E_NPU_OP_RESV_CASCADE_MASK) == X1E_NPU_OP_RESV_CASCADE_MAGIC) {
            uint32_t used = 0u, ph[3] = { 0u, 0u, 0u };
            const int crc = x1e_exec_dw_cascade(ops, hdr->n_ops, oi, hdr->n_tensors, rt, vtcm_base, scratch_cap,
                                                pool_run_fn, &used, prof_on ? ph : NULL);
            if (crc < 0) { exec_rc = crc; goto out_unlock; }
            if (crc == 0) {
                is_written[ops[oi + used - 1u].out] = 1u;
                /* per-phase attribution: each op of the group gets its own phase time (PRE / DW / POST);
                 * the rest of the group time (setup) stays on the first op */
                const uint32_t has_pre = (op->resv & X1E_NPU_OP_RESV_CASCADE_PRE) ? 1u : 0u;
                const uint32_t tot = prof_on ? (uint32_t)(HAP_perf_get_time_us() - t_op0) : 0u;
                for (uint32_t k = 0u; k < used; ++k) {
                    if (k && prof) prof[oi + k] = read_pcycles();
                    if (!prof_on || oi + k >= 1024u) continue;
                    const uint32_t phase = has_pre ? k : k + 1u;
                    g_x1e_prof_op_us[oi + k] = ph[phase];
                }
                if (prof_on && oi < 1024u) {
                    const uint32_t sum = ph[0] + ph[1] + ph[2];
                    g_x1e_prof_op_us[oi] += (tot > sum) ? (tot - sum) : 0u;
                }
                oi += used - 1u;
                continue;
            }
        }
#endif
        is_written[op->out] = 1u;
        const x1e_gtensor_resolved_t *to = &rt[op->out];

        switch (op->opcode) {
        case X1E_NPU_GOP_GEMM_F16: {
            if (op->n_inputs < 2u || op->in[0] >= hdr->n_tensors || op->in[1] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            const x1e_gtensor_resolved_t *ta = &rt[op->in[0]];
            const x1e_gtensor_resolved_t *tb = &rt[op->in[1]];
            const __fp16 *bias = (op->n_inputs >= 3u && op->in[2] < hdr->n_tensors) ? (const __fp16 *)rt[op->in[2]].ptr : NULL;
            const uint32_t M = op->p[0], N = op->p[1], K = op->p[2];
            uint32_t gflags = (uint32_t)op->flags | X1E_NPU_FLAG_WITH_ACT(op->act);
            if (ta->dtype == X1E_NPU_DTYPE_HMX_F16_PREPACK) gflags |= X1E_NPU_CONV_FLAG_A_PREPACKED;
            if (tb->dtype == X1E_NPU_DTYPE_HMX_F16_PREPACK) gflags |= X1E_NPU_GEMM_FLAG_B_PREPACKED;
            if (tb->dtype == X1E_NPU_DTYPE_HMX_TILE_NC)     gflags |= X1E_NPU_CONV_FLAG_IN_TILE_NC;
            if (to->dtype == X1E_NPU_DTYPE_HMX_TILE_NC)     gflags |= X1E_NPU_CONV_FLAG_OUT_TILE_NC;
            int rc = x1e_hmx_gemm_f16(vtcm_base, scratch_cap, pool_run_fn, M, N, K, gflags,
                                      (const __fp16 *)ta->ptr, (const __fp16 *)tb->ptr, bias, op->p[3], (__fp16 *)to->ptr);
            if (rc != 0) { exec_rc = rc; goto out_unlock; }
            break;
        }

        case X1E_NPU_GOP_GEMM_W8A8: {
            if (op->n_inputs < 2u || op->in[0] >= hdr->n_tensors || op->in[1] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            const __fp16 *bias = (op->n_inputs >= 3u && op->in[2] < hdr->n_tensors) ? (const __fp16 *)rt[op->in[2]].ptr : NULL;
            const float *ws = (op->n_inputs >= 4u && op->in[3] < hdr->n_tensors) ? (const float *)rt[op->in[3]].ptr : NULL;
            int rc = x1e_hmx_gemm_w8a8(vtcm_base, scratch_cap, op->p[0], op->p[1], op->p[2],
                                       (uint32_t)op->flags | X1E_NPU_FLAG_WITH_ACT(op->act),
                                       rt[op->in[0]].ptr, (const int8_t *)rt[op->in[1]].ptr, ws, bias, (__fp16 *)to->ptr);
            if (rc != 0) { exec_rc = rc; goto out_unlock; }
            break;
        }

        case X1E_NPU_GOP_CONV2D_F16: {
            if (op->n_inputs < 2u || op->in[0] >= hdr->n_tensors || op->in[1] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            const x1e_gtensor_resolved_t *tw = &rt[op->in[1]];
            const __fp16 *bias = (op->n_inputs >= 3u && op->in[2] < hdr->n_tensors) ? (const __fp16 *)rt[op->in[2]].ptr : NULL;
            const uint32_t Nb = op->p[0], Ci = op->p[1], Hi = op->p[2], Wi = op->p[3];
            const uint32_t Co = op->p[4], KH = op->p[5], KW = op->p[6];
            const uint32_t sh = op->p[7] ? op->p[7] : 1u, sw = op->p[8] ? op->p[8] : 1u;
            const uint32_t ph = op->p[9], pw = op->p[10], groups = op->p[11] ? op->p[11] : 1u;
            const int explicit_shape = (op->flags & X1E_NPU_CONV_FLAG_EXPLICIT_HW) != 0u;
            const uint32_t Ho = explicit_shape ? to->dims[2] : (Hi + 2u * ph - KH) / sh + 1u;
            const uint32_t Wo = explicit_shape ? to->dims[3] : (Wi + 2u * pw - KW) / sw + 1u;
            if (explicit_shape && (!Ho || !Wo || (uint64_t)Nb * Co * Ho * Wo > to->byte_size / 2u ||
                Hi + ph < KH || Wi + pw < KW || (Ho - 1u) * (uint64_t)sh >= Hi + ph || (Wo - 1u) * (uint64_t)sw >= Wi + pw)) {
                exec_rc = -105; goto out_unlock;
            }
            const uint32_t tile_row = (ti->dtype == X1E_NPU_DTYPE_HMX_TILE_NC &&
                                       ti->byte_size != ((Ci + 31u) >> 5) * ((Hi * Wi + 31u) >> 5) * X1E_HMX_TILE_BYTES)
                                      ? X1E_NPU_CONV_FLAG_TILE_ROW : 0u;
            const uint32_t cflags = (uint32_t)op->flags | X1E_NPU_FLAG_WITH_ACT(op->act)
                                  | tile_row
                                  | ((tw->dtype == X1E_NPU_DTYPE_HMX_F16_PREPACK) ? X1E_NPU_GEMM_FLAG_B_PREPACKED : 0u)
                                  | ((ti->dtype == X1E_NPU_DTYPE_HMX_TILE_NC) ? X1E_NPU_CONV_FLAG_IN_TILE_NC : 0u)
                                  | ((to->dtype == X1E_NPU_DTYPE_HMX_TILE_NC) ? X1E_NPU_CONV_FLAG_OUT_TILE_NC : 0u);
            if (groups == Ci && Ci == Co && KH == 3u && KW == 3u && sh == sw && ph == pw) {
                dwconv3_v2_ctx_t dctx = { Co, Hi, Wi, sh, ph, op->act, Ho, Wo, (op->flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u, Nb,
                                          (const __fp16 *)ti->ptr, (const __fp16 *)tw->ptr, bias, (__fp16 *)to->ptr };
                x1e_dw_stage_setup(&dctx, vtcm_base, vtcm_size, scratch_cap);
                pool_run_fn(4u, dwconv3_v2_worker, &dctx);
            } else if (groups == Ci && Ci == Co && KH == 5u && KW == 5u && sh == sw && (sh == 1u || sh == 2u) &&
                       ph == pw && (ph == 0u || ph == 2u || (explicit_shape && ph == 1u && sh == 2u)) &&
                       !(cflags & (X1E_NPU_FLAG_NHWC | X1E_NPU_GEMM_FLAG_B_PREPACKED | X1E_NPU_CONV_FLAG_KW_PADDED))) {
                x1e_dwconv5_ctx_t d5ctx = { Co, Hi, Wi, sh, ph, op->act, Ho, Wo, Nb,
                                            (const __fp16 *)ti->ptr, (const __fp16 *)tw->ptr, bias, (__fp16 *)to->ptr };
                pool_run_fn((Nb * Co >= 4u) ? 4u : 1u, x1e_dwconv5_worker, &d5ctx);
            } else if (groups == Ci && Ci == Co && KH == 1u && Hi == 1u && Ho == 1u && sw == 1u &&
                       !(cflags & (X1E_NPU_FLAG_NHWC | X1E_NPU_GEMM_FLAG_B_PREPACKED))) {
                const uint32_t kw_stride = (cflags & X1E_NPU_CONV_FLAG_KW_PADDED) ? (KW + (KW & 1u)) : KW;
                x1e_dwconv1d_ctx_t d1ctx = {
                    (const __fp16 *)ti->ptr, (const __fp16 *)tw->ptr, bias, (__fp16 *)to->ptr,
                    Nb, Ci, Wi, Wo, KW, kw_stride, pw, op->act
                };
                pool_run_fn((Nb * Ci >= 4u) ? 4u : 1u, x1e_dwconv1d_worker, &d1ctx);
            } else if (groups == 1u) {
                int rc = x1e_hmx_conv2d_f16(vtcm_base, scratch_cap, pool_run_fn,
                                            Nb, Ci, Hi, Wi, Co, KH, KW, sh, sw, ph, pw, 1u, 1u,
                                            Ho, Wo, cflags, (const __fp16 *)ti->ptr, (const __fp16 *)tw->ptr, bias, (__fp16 *)to->ptr);
                if (rc != 0) { exec_rc = rc; goto out_unlock; }
            } else {
                if (!(cflags & (X1E_NPU_FLAG_NHWC | X1E_NPU_GEMM_FLAG_B_PREPACKED | X1E_NPU_CONV_FLAG_QF32 | X1E_NPU_CONV_FLAG_IN_TILE_NC)) &&
                    x1e_hmx_conv2d_nchw_t(vtcm_base, scratch_cap, pool_run_fn, Nb, Ci, Hi, Wi, Co, KH, KW, sh, sw,
                                          ph, pw, 1u, 1u, Ho, Wo, op->act, groups,
                                          (cflags & X1E_NPU_CONV_FLAG_KW_PADDED) ? 1u : 0u,
                                          (cflags & X1E_NPU_CONV_FLAG_A_PREPACKED) ? ((cflags & X1E_NPU_CONV_FLAG_IG3) ? 2u : 1u) : 0u,
                                          (cflags & X1E_NPU_CONV_FLAG_OUT_TILE_NC) ? 1u : 0u,
                                          (const __fp16 *)ti->ptr,
                                          (const __fp16 *)tw->ptr, bias, (__fp16 *)to->ptr) == 0) break;
                if (cflags & X1E_NPU_CONV_FLAG_KW_PADDED) { exec_rc = -101; goto out_unlock; }
                if ((cflags & (X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_CONV_FLAG_IG3)) == (X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_CONV_FLAG_IG3)) { exec_rc = -103; goto out_unlock; }
                /* Group convolution (each group g handles Ci/groups -> Co/groups in NCHW) */
                const uint32_t ci_g = Ci / groups, co_g = Co / groups;
                for (uint32_t nb = 0u; nb < Nb; ++nb) {
                    for (uint32_t g = 0u; g < groups; ++g) {
                        int rc = x1e_hmx_conv2d_f16(vtcm_base, scratch_cap, pool_run_fn,
                                                    1u, ci_g, Hi, Wi, co_g, KH, KW, sh, sw, ph, pw, 1u, 1u,
                                                    Ho, Wo, cflags,
                                                    (const __fp16 *)ti->ptr + ((size_t)nb * Ci + (size_t)g * ci_g) * Hi * Wi,
                                                    (const __fp16 *)tw->ptr + (size_t)g * co_g * ci_g * KH * KW,
                                                    bias ? (bias + (size_t)g * co_g) : NULL,
                                                    (__fp16 *)to->ptr + ((size_t)nb * Co + (size_t)g * co_g) * Ho * Wo);
                        if (rc != 0) { exec_rc = rc; goto out_unlock; }
                    }
                }
            }
            break;
        }

        case X1E_NPU_GOP_DWCONV3_F16: {
            if (op->n_inputs < 2u) { exec_rc = -10; goto out_unlock; }
            const __fp16 *bias = (op->n_inputs >= 3u && op->in[2] < hdr->n_tensors) ? (const __fp16 *)rt[op->in[2]].ptr : NULL;
            dwconv3_v2_ctx_t dctx = {
                op->p[0], op->p[1], op->p[2], op->p[3] ? op->p[3] : 1u, op->p[4], op->act,
                op->p[5], op->p[6], (op->flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u, op->p[7] ? op->p[7] : 1u,
                (const __fp16 *)rt[op->in[0]].ptr, (const __fp16 *)rt[op->in[1]].ptr, bias, (__fp16 *)to->ptr
            };
            x1e_dw_stage_setup(&dctx, vtcm_base, vtcm_size, scratch_cap);
            pool_run_fn(4u, dwconv3_v2_worker, &dctx);
            break;
        }

        case X1E_NPU_GOP_BINARY_EW: {
            if (op->n_inputs < 2u) { exec_rc = -10; goto out_unlock; }
            const x1e_gtensor_resolved_t *ta = &rt[op->in[0]];
            const x1e_gtensor_resolved_t *tb = &rt[op->in[1]];
            const uint32_t bin_op = op->p[0];
            const uint32_t elms_o = x1e_gtensor_elms(to);
            const uint32_t elms_b = x1e_gtensor_elms(tb);
            const uint32_t bcast_mode = op->p[1]; /* 0=same/elemwise, 1=scalar_b, 2=channel(NCHW C=p[2],HW=p[3]), 3=lastdim(M*N,N=p[2]) */
            const uint32_t ew_C = op->p[2] ? op->p[2] : 1u, ew_HW = op->p[3] ? op->p[3] : 1u;
            if (ta->dtype == X1E_NPU_DTYPE_HMX_TILE_NC && tb->dtype == X1E_NPU_DTYPE_HMX_TILE_NC &&
                to->dtype == X1E_NPU_DTYPE_HMX_TILE_NC && bcast_mode == 0u &&
                ta->byte_size == to->byte_size && tb->byte_size == to->byte_size &&
                bin_op <= X1E_NPU_BIN_MAX) {
                const uint32_t tile_elms = to->byte_size >> 1;
                const uint32_t nt = (tile_elms >= 8192u) ? 4u : 1u;
                const uint32_t run_sz = (nt > 1u) ? ((((tile_elms + nt - 1u) / nt) + 63u) & ~63u) : 4096u;
                x1e_ew_ctx_t ec = { (const __fp16 *)ta->ptr, (const __fp16 *)tb->ptr, (__fp16 *)to->ptr,
                                    0u, run_sz, tile_elms, 0u, 0u, bin_op, op->act };
                ec.rows = (tile_elms + ec.run - 1u) / ec.run;
                pool_run_fn(nt, x1e_ew_worker, &ec);
            } else if (ta->dtype == X1E_NPU_DTYPE_HMX_TILE_NC && tb->dtype == X1E_NPU_DTYPE_FP16 &&
                       to->dtype == X1E_NPU_DTYPE_HMX_TILE_NC && bcast_mode == 2u &&
                       bin_op == X1E_NPU_BIN_MUL && op->act == X1E_NPU_ACT_NONE &&
                       ta->byte_size == to->byte_size && ew_C > 0u) {
                const uint32_t n_ct = (ew_C + 31u) >> 5;
                const uint32_t n_nt = (n_ct > 0u) ? (to->byte_size / (n_ct * X1E_HMX_TILE_BYTES)) : 0u;
                x1e_tile_nc_mul_ch_ctx_t mc = { (const __fp16 *)ta->ptr, (const __fp16 *)tb->ptr, (__fp16 *)to->ptr,
                                                n_nt, n_ct, ew_C };
                pool_run_fn((n_nt >= 4u) ? 4u : 1u, x1e_tile_nc_mul_ch_worker, &mc);
            } else if (ta->dtype == X1E_NPU_DTYPE_FP16 && tb->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16 &&
                x1e_gtensor_elms(ta) == elms_o && bin_op <= X1E_NPU_BIN_MAX &&
                ((bcast_mode == 0u && elms_b == elms_o) || (bcast_mode == 1u && elms_b >= 1u) ||
                 (bcast_mode == 2u && elms_b >= ew_C && (elms_o % ew_HW) == 0u) ||
                 (bcast_mode == 3u && elms_b >= ew_C && (elms_o % ew_C) == 0u))) {
                const uint32_t nt = (elms_o >= 8192u) ? 4u : 1u;
                x1e_ew_ctx_t ec = { (const __fp16 *)ta->ptr, (const __fp16 *)tb->ptr, (__fp16 *)to->ptr,
                                    0u, 0u, elms_o, 0u, 1u, bin_op, op->act };
                if (bcast_mode == 2u)      { ec.run = ew_HW; ec.b_mode = 1u; ec.bC = ew_C; }
                else if (bcast_mode == 3u) { ec.run = ew_C;  ec.b_mode = 2u; }
                else                       { ec.run = (nt > 1u) ? ((((elms_o + nt - 1u) / nt) + 63u) & ~63u) : 4096u; ec.b_mode = (bcast_mode == 1u) ? 1u : 0u; }
                ec.rows = (elms_o + ec.run - 1u) / ec.run;
                pool_run_fn(nt, x1e_ew_worker, &ec);
            } else if (bcast_mode == 4u && ta->dtype == X1E_NPU_DTYPE_FP16 &&
                       tb->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16 &&
                       bin_op <= X1E_NPU_BIN_MAX) {
                uint32_t od[4], sa[4], sb[4];
                for (int k = 0; k < 4; ++k) od[k] = to->dims[k] ? to->dims[k] : 1u;
                x1e_bcast_st4(ta->dims, od, sa);
                x1e_bcast_st4(tb->dims, od, sb);
                if (sa[3] <= 1u && sb[3] <= 1u) {
                    x1e_ew_bcast4_ctx_t bc = {
                        (const __fp16 *)ta->ptr, (const __fp16 *)tb->ptr, (__fp16 *)to->ptr,
                        {od[0], od[1], od[2], od[3]}, {sa[0], sa[1], sa[2], sa[3]},
                        {sb[0], sb[1], sb[2], sb[3]}, bin_op, op->act
                    };
                    const uint32_t rows = od[0] * od[1] * od[2];
                    pool_run_fn((elms_o >= 4096u && rows >= 4u) ? 4u : 1u, x1e_ew_bcast4_worker, &bc);
                } else {
                    x1e_op_bin_ew_scalar(op, ta, tb, to, bin_op, elms_o, elms_b, bcast_mode);
                }
            } else {
                x1e_op_bin_ew_scalar(op, ta, tb, to, bin_op, elms_o, elms_b, bcast_mode);
            }
            break;
        }

        case X1E_NPU_GOP_UNARY_ACT: {
            const x1e_gtensor_resolved_t *ta = &rt[op->in[0]];
            const uint32_t elms = x1e_gtensor_elms(to);
            const uint32_t uact = op->act ? op->act : op->p[0];
            if ((ta->dtype == X1E_NPU_DTYPE_FP16 || ta->dtype == X1E_NPU_DTYPE_HMX_TILE_NC) &&
                to->dtype == ta->dtype && ta->byte_size == to->byte_size && uact <= X1E_NPU_ACT_GELU_SIGMOID) {
                const uint32_t uelms = (ta->dtype == X1E_NPU_DTYPE_HMX_TILE_NC) ? (to->byte_size >> 1) : elms;
                x1e_unary_ctx_t uc = { (const __fp16 *)ta->ptr, (__fp16 *)to->ptr, uelms, uact };
                pool_run_fn((uelms >= 4096u) ? 4u : 1u, uact == X1E_NPU_ACT_GELU_SIGMOID ? x1e_gelu_sigmoid_worker : x1e_unary_worker, &uc);
                break;
            }
            for (uint32_t i = 0u; i < elms; ++i) x1e_write_val(to, i, x1e_apply_act(x1e_read_val(ta, i), uact));
            break;
        }

        case X1E_NPU_GOP_NORM: {
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            const uint32_t norm_kind = op->p[0];
            float eps = 1e-5f;
            __builtin_memcpy(&eps, &op->p[1], 4u);
            if (eps <= 0.0f) eps = 1e-5f;
            if (norm_kind == X1E_NPU_NORM_BATCH) {
                x1e_op_norm_scalar(op, rt, hdr->n_tensors, ti, to, norm_kind, eps, 0u, 0u);
            } else {
                /* LayerNorm / RMSNorm along last axis D = p[2] across R rows */
                const x1e_gtensor_resolved_t *tg = (op->n_inputs >= 2u && op->in[1] < hdr->n_tensors) ? &rt[op->in[1]] : NULL;
                const x1e_gtensor_resolved_t *tb = (op->n_inputs >= 3u && op->in[2] < hdr->n_tensors) ? &rt[op->in[2]] : NULL;
                const uint32_t D = op->p[2] ? op->p[2] : to->dims[3];
                const uint32_t R = x1e_gtensor_elms(ti) / D;
                if (ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16 &&
                    (!tg || tg->dtype == X1E_NPU_DTYPE_FP16) && (!tb || tb->dtype == X1E_NPU_DTYPE_FP16)) {
                    x1e_layernorm_ctx_t lc = {
                        (const __fp16 *)ti->ptr, tg, tb, (__fp16 *)to->ptr,
                        R, D, (norm_kind == X1E_NPU_NORM_LAYER) ? 1u : 0u, op->act, eps,
                        tg ? x1e_gtensor_elms(tg) : 0u, tb ? x1e_gtensor_elms(tb) : 0u
                    };
                    pool_run_fn((R >= 4u) ? 4u : 1u, x1e_layernorm_worker, &lc);
                    break;
                }
                x1e_op_norm_scalar(op, rt, hdr->n_tensors, ti, to, norm_kind, eps, D, R);
            }
            break;
        }

        case X1E_NPU_GOP_SOFTMAX: {
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            const uint32_t D = op->p[0] ? op->p[0] : x1e_gtensor_elms(ti);
            const uint32_t inner = op->p[2] ? op->p[2] : 1u;
            if (inner > 1u && ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                const uint32_t outer = op->p[1] ? op->p[1] : (x1e_gtensor_elms(ti) / (D * inner));
                HVX_Vector *room = 4u * 2u * (size_t)D * sizeof(HVX_Vector) <= scratch_cap ? (HVX_Vector *)(vtcm_base + X1E_VTCM_SCRATCH_BASE_OFF) : NULL;
                x1e_softmax_ctx_t sc = { ti, to, D, outer, inner, room };
                const uint32_t blks = outer * ((inner + 63u) >> 6);
                pool_run_fn((blks >= 4u) ? 4u : 1u, x1e_softmax_axis_worker, &sc);
                break;
            }
            const uint32_t R = x1e_gtensor_elms(ti) / D;
            if (D == 2u && R >= 64u && ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                x1e_softmax_ctx_t s2 = { ti, to, 2u, R, 1u };
                pool_run_fn(4u, x1e_softmax2_worker, &s2);
                break;
            }
            x1e_softmax_ctx_t sc = { ti, to, D, R, 1u };
            pool_run_fn((R >= 64u) ? 4u : 1u, x1e_softmax_worker, &sc);
            break;
        }

        case X1E_NPU_GOP_POOL: {
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            const uint32_t ptype = op->p[0], Nb = op->p[1] ? op->p[1] : 1u, C = op->p[2];
            const uint32_t Hi = op->p[3], Wi = op->p[4], KH = op->p[5], KW = op->p[6];
            const uint32_t sh = op->p[7] ? op->p[7] : 1u, sw = op->p[8] ? op->p[8] : 1u;
            const uint32_t ph = op->p[9], pw = op->p[10];
            const uint32_t Ho = (ptype == X1E_NPU_POOL_GLOBAL_AVG) ? 1u : ((Hi + 2u * ph - KH) / sh + 1u);
            const uint32_t Wo = (ptype == X1E_NPU_POOL_GLOBAL_AVG) ? 1u : ((Wi + 2u * pw - KW) / sw + 1u);
            const uint32_t nhwc = (op->flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u;
            const uint32_t kH = (ptype == X1E_NPU_POOL_GLOBAL_AVG) ? Hi : KH;
            const uint32_t kW = (ptype == X1E_NPU_POOL_GLOBAL_AVG) ? Wi : KW;
            if (!nhwc && ptype != X1E_NPU_POOL_GLOBAL_AVG && KH == 2u && KW == 2u && sh == 2u && sw == 2u &&
                ph == 0u && pw == 0u && Ho * 2u <= Hi && Wo * 2u <= Wi &&
                ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                x1e_pool22_ctx_t pc = { (const __fp16 *)ti->ptr, (__fp16 *)to->ptr, Nb * C, Hi, Wi, Ho, Wo,
                                        (ptype == X1E_NPU_POOL_MAX) ? 1u : 0u, op->act };
                pool_run_fn((Nb * C * Ho >= 16u) ? 4u : 1u, x1e_pool22_worker, &pc);
                break;
            }
            if (!nhwc && ptype != X1E_NPU_POOL_GLOBAL_AVG && KH == 2u && sh == 2u && ph == 0u && sw == 1u &&
                (KW == 1u || KW == 2u) && pw <= 1u && !(KW == 1u && pw != 0u) &&
                Ho * 2u <= Hi && ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                x1e_pool2_sw1_ctx_t pc1 = { (const __fp16 *)ti->ptr, (__fp16 *)to->ptr, Nb * C, Hi, Wi, Ho, Wo,
                                            KW, pw, (ptype == X1E_NPU_POOL_MAX) ? 1u : 0u, op->act };
                pool_run_fn((Nb * C * Ho >= 16u) ? 4u : 1u, x1e_pool2_sw1_worker, &pc1);
                break;
            }
            if (!nhwc && ptype == X1E_NPU_POOL_GLOBAL_AVG && op->act == X1E_NPU_ACT_NONE &&
                ti->dtype == X1E_NPU_DTYPE_HMX_TILE_NC && Nb == 1u && Hi * Wi >= 1u) {
                const uint32_t n_ct = (C + 31u) >> 5;
                const uint32_t n_nt = (n_ct > 0u) ? (ti->byte_size / (n_ct * X1E_HMX_TILE_BYTES)) : 0u;
                x1e_tile_nc_rsum_ctx_t trc = { (const __fp16 *)ti->ptr, to, C, Hi * Wi, n_nt, n_ct, 1u };
                pool_run_fn((n_ct >= 2u) ? 4u : 1u, x1e_tile_nc_rsum_worker, &trc);
                break;
            }
            if (!nhwc && ptype == X1E_NPU_POOL_GLOBAL_AVG && op->act == X1E_NPU_ACT_NONE &&
                ti->dtype == X1E_NPU_DTYPE_FP16 && Hi * Wi >= 1u) {
                x1e_rsum_ctx_t rc = { (const __fp16 *)ti->ptr, to, Nb * C, Hi * Wi, 1u };
                pool_run_fn((Nb * C >= 4u) ? 4u : 1u, x1e_rsum_worker, &rc);
                break;
            }
            x1e_op_pool_scalar(op, ti, to, ptype, Nb, C, Hi, Wi, sh, sw, ph, pw, Ho, Wo, nhwc, kH, kW);
            break;
        }

        case X1E_NPU_GOP_RESIZE: {
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            const uint32_t mode = op->p[0], Nb = op->p[1] ? op->p[1] : 1u, C = op->p[2];
            const uint32_t Hi = op->p[3], Wi = op->p[4], Ho = op->p[5], Wo = op->p[6];
            const uint32_t nhwc = (op->flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u;
            const uint32_t align_corners = op->p[7];
            if (mode == 1u && !nhwc && Ho == 2u * Hi && Wo == 2u * Wi && Hi > 0u &&
                Wi > 0u && ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                x1e_rsz2_ctx_t rc2 = { (const __fp16 *)ti->ptr, (__fp16 *)to->ptr, Nb * C, Hi, Wi };
                pool_run_fn((Nb * C * Hi >= 16u) ? 4u : 1u, x1e_rsz_near2_worker, &rc2);
                break;
            }
            if (mode != 1u && !nhwc && !align_corners && Ho == 2u * Hi && Wo == 2u * Wi && Hi > 0u &&
                Wi > 0u && Wi <= X1E_RSZ2_MAXW && ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                x1e_rsz2_ctx_t rc2 = { (const __fp16 *)ti->ptr, (__fp16 *)to->ptr, Nb * C, Hi, Wi };
                pool_run_fn(4u, x1e_rsz2_worker, &rc2);
                break;
            }
            if (mode != 1u && !nhwc && Ho > 0u && Wo > 0u && Wo <= 1024u &&
                ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16) {
                x1e_rsz_bilin_ctx_t bctx = { (const uint16_t *)ti->ptr, (uint16_t *)to->ptr, Nb * C, Hi, Wi, Ho, Wo, align_corners };
                pool_run_fn((Nb * C * Ho >= 4u) ? 4u : 1u, x1e_rsz_bilin_f16_worker, &bctx);
                break;
            }
            x1e_op_resize_scalar(ti, to, mode, Nb, C, Hi, Wi, Ho, Wo, nhwc, align_corners);
            break;
        }

        case X1E_NPU_GOP_CONCAT: {
            /* Concat along axis=op->p[0] (default channel C in NCHW: axis=1, NHWC: axis=3) */
            const uint32_t outer = op->p[1] ? op->p[1] : 1u;
            const uint32_t inner = op->p[2] ? op->p[2] : 1u;
            uint32_t c_off = 0u, tot_c = 0u;
            for (uint32_t k = 0u; k < op->n_inputs && k < 4u; ++k) {
                tot_c += x1e_gtensor_elms(&rt[op->in[k]]) / (outer * inner);
            }
            for (uint32_t k = 0u; k < op->n_inputs && k < 4u; ++k) {
                const x1e_gtensor_resolved_t *ti = &rt[op->in[k]];
                const uint32_t ck = x1e_gtensor_elms(ti) / (outer * inner);
                const uint32_t esz = (ti->dtype == X1E_NPU_DTYPE_FP16) ? 2u : (ti->dtype == X1E_NPU_DTYPE_FP32 ? 4u : 0u);
                if (esz && ti->dtype == to->dtype) {
                    const size_t ck_bytes = (size_t)ck * inner * esz;
                    if (outer >= 4u && (size_t)outer * ck_bytes >= 2048u && ck_bytes < 4096u) {
                        x1e_concat_outer_ctx_t oc = {
                            (uint8_t *)to->ptr, (const uint8_t *)ti->ptr, outer,
                            (uint32_t)ck_bytes, (uint32_t)((size_t)tot_c * inner * esz),
                            (uint32_t)((size_t)c_off * inner * esz)
                        };
                        pool_run_fn(4u, x1e_concat_outer_worker, &oc);
                    } else {
                        for (uint32_t o = 0u; o < outer; ++o) {
                            const uint32_t sbase = o * ck * inner;
                            const uint32_t dbase = (o * tot_c + c_off) * inner;
                            hmx_copy_4t_ctx_t cc = { (uint8_t *)to->ptr + (size_t)dbase * esz,
                                                     (const uint8_t *)ti->ptr + (size_t)sbase * esz,
                                                     ck_bytes };
                            if (cc.dst == cc.src) continue;
                            if (cc.bytes >= 4096u) pool_run_fn(4u, x1e_memcpy_4t_worker, &cc);
                            else __builtin_memcpy(cc.dst, cc.src, cc.bytes);
                        }
                    }
                    c_off += ck;
                    continue;
                }
                for (uint32_t o = 0u; o < outer; ++o) {
                    const uint32_t sbase = o * ck * inner;
                    const uint32_t dbase = (o * tot_c + c_off) * inner;
                    for (uint32_t x = 0u; x < ck * inner; ++x) x1e_write_val(to, dbase + x, x1e_read_val(ti, sbase + x));
                }
                c_off += ck;
            }
            break;
        }

        case X1E_NPU_GOP_RESHAPE_CPY: {
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            if (op->flags & (X1E_NPU_CPY_FLAG_BPR64_UNPACK | X1E_NPU_CPY_FLAG_BPR64_PACK)) {
                const uint32_t is_pack = (op->flags & X1E_NPU_CPY_FLAG_BPR64_PACK) ? 1u : 0u;
                const uint32_t rows = op->p[0], row_bytes = op->p[1], bpr64 = op->p[2];
                const uint16_t ext_tid = is_pack ? op->out : op->in[0];
                const size_t ext_nlen = (ts[ext_tid].loc == X1E_NPU_TLOC_EXT_BUF)
                                        ? (size_t)pra[ts[ext_tid].ext_idx].buf.nLen
                                        : (size_t)rt[ext_tid].byte_size;
                const int use_bpr64 = (rows > 1u && row_bytes > 0u && (row_bytes % 64u) != 0u &&
                                       bpr64 >= row_bytes && ext_nlen >= (size_t)bpr64 * rows);
                if (use_bpr64) {
                    x1e_bpr64_rowcpy_ctx_t rc = {
                        (uint8_t *)to->ptr, (const uint8_t *)ti->ptr,
                        rows, row_bytes,
                        is_pack ? row_bytes : bpr64,
                        is_pack ? bpr64 : row_bytes,
                        is_pack
                    };
                    pool_run_fn((rows >= 4u) ? 4u : 1u, x1e_bpr64_rowcpy_worker, &rc);
                    if (is_pack) g_exec_flush_bytes[op->out] = rows * bpr64;
                    break;
                }
            }
            const uint32_t elms = x1e_gtensor_elms(to);
            if (ti->dtype == to->dtype && ti->byte_size == to->byte_size) {
                if (to->ptr == ti->ptr) break;
                if (to->byte_size >= 4096u) {
                    hmx_copy_4t_ctx_t mc = { (uint8_t *)to->ptr, (const uint8_t *)ti->ptr, to->byte_size };
                    pool_run_fn(4u, x1e_memcpy_4t_worker, &mc);
                } else {
                    __builtin_memcpy(to->ptr, ti->ptr, to->byte_size);
                }
            } else {
                for (uint32_t i = 0u; i < elms; ++i) x1e_write_val(to, i, x1e_read_val(ti, i));
            }
            break;
        }

        case X1E_NPU_GOP_TRANSPOSE: {
            const x1e_gtensor_resolved_t *ti = &rt[op->in[0]];
            const uint32_t d0 = op->p[0] ? op->p[0] : 1u, d1 = op->p[1] ? op->p[1] : 1u;
            const uint32_t d2 = op->p[2] ? op->p[2] : 1u, d3 = op->p[3] ? op->p[3] : 1u;
            const uint32_t p0 = op->p[4], p1 = op->p[5], p2 = op->p[6], p3 = op->p[7];
            const uint32_t od[4] = { d0, d1, d2, d3 };
            const uint32_t nd[4] = { od[p0], od[p1], od[p2], od[p3] };
            const uint32_t is[4] = { d1 * d2 * d3, d2 * d3, d3, 1u };
            const uint32_t os[4] = { nd[1] * nd[2] * nd[3], nd[2] * nd[3], nd[3], 1u };
            (void)is;
            const int t_f16 = (ti->dtype == X1E_NPU_DTYPE_FP16 && to->dtype == X1E_NPU_DTYPE_FP16);
            if (t_f16 && p0 == 0u && p1 == 2u && p2 == 3u && p3 == 1u && d2 * d3 > 1u) {
                /* NCHW -> NHWC: H and W keep their order, so this is [d0][C][H*W] -> [d0][H*W][C] */
                if (d1 == 2u || d1 == 4u || d1 == 8u || d1 == 16u) {
                    x1e_nc2pc_ctx_t nc = { (const __fp16 *)ti->ptr, (__fp16 *)to->ptr, d0, d1, d2 * d3 };
                    pool_run_fn((d0 * d2 * d3 >= 1024u) ? 4u : 1u, x1e_nc2pc_pow2_worker, &nc);
                    break;
                }
                /* merged view hits Fast Path 2 (d2 == 1, perm 0,2,3,1) */
                const uint32_t m3 = d2 * d3;
                x1e_transpose_ctx_t tm = { ti, to, { d0, d1, 1u, m3 }, { p0, p1, p2, p3 }, { m3 * d1, m3 * d1, d1, 1u } };
                pool_run_fn((d0 * d1 * m3 >= 4096u) ? 4u : 1u, x1e_transpose_worker, &tm);
                break;
            }
            x1e_transpose_ctx_t tc = { ti, to, { d0, d1, d2, d3 }, { p0, p1, p2, p3 }, { os[0], os[1], os[2], os[3] } };
            pool_run_fn((d0 * d1 * d2 * d3 >= 4096u) ? 4u : 1u, x1e_transpose_worker, &tc);
            break;
        }

        case X1E_NPU_GOP_MATMUL_BATCH: {
            const x1e_gtensor_resolved_t *ta = &rt[op->in[0]];
            const x1e_gtensor_resolved_t *tb = &rt[op->in[1]];
            const uint32_t B = op->p[0] ? op->p[0] : 1u, M = op->p[1], N = op->p[2], K = op->p[3];
            const uint32_t gflags = (uint32_t)op->flags | X1E_NPU_FLAG_WITH_ACT(op->act);
            for (uint32_t b = 0u; b < B; ++b) {
                const __fp16 *ap = (const __fp16 *)ta->ptr + (size_t)b * M * K;
                const __fp16 *bp = (const __fp16 *)tb->ptr + (size_t)b * K * N;
                __fp16 *cp = (__fp16 *)to->ptr + (size_t)b * M * N;
                int rc = x1e_hmx_gemm_f16(vtcm_base, scratch_cap, pool_run_fn, M, N, K, gflags, ap, bp, NULL, 0u, cp);
                if (rc != 0) { exec_rc = rc; goto out_unlock; }
            }
            break;
        }

        case X1E_NPU_GOP_SLICE:
            if (op->n_inputs < 1u || op->in[0] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            x1e_op_slice(op, &rt[op->in[0]], to, pool_run_fn);
            break;

        case X1E_NPU_GOP_TILE:
            if (op->n_inputs < 1u || op->in[0] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            x1e_op_tile(op, &rt[op->in[0]], to);
            break;

        case X1E_NPU_GOP_REDUCE:
            if (op->n_inputs < 1u || op->in[0] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            if ((op->p[0] == X1E_NPU_RED_SUM || op->p[0] == X1E_NPU_RED_MEAN) && (op->p[3] ? op->p[3] : 1u) == 1u &&
                rt[op->in[0]].dtype == X1E_NPU_DTYPE_HMX_TILE_NC && (op->p[2] ? op->p[2] : 1u) >= 1u) {
                const uint32_t C_red = op->p[1] ? op->p[1] : 1u;
                const uint32_t n_ct = (C_red + 31u) >> 5;
                const uint32_t n_nt = (n_ct > 0u) ? (rt[op->in[0]].byte_size / (n_ct * X1E_HMX_TILE_BYTES)) : 0u;
                x1e_tile_nc_rsum_ctx_t trc = { (const __fp16 *)rt[op->in[0]].ptr, to, C_red, op->p[2], n_nt, n_ct,
                                               (op->p[0] == X1E_NPU_RED_MEAN) ? 1u : 0u };
                pool_run_fn((n_ct >= 2u) ? 4u : 1u, x1e_tile_nc_rsum_worker, &trc);
                break;
            }
            if ((op->p[0] == X1E_NPU_RED_SUM || op->p[0] == X1E_NPU_RED_MEAN) && (op->p[3] ? op->p[3] : 1u) == 1u &&
                rt[op->in[0]].dtype == X1E_NPU_DTYPE_FP16 && (op->p[2] ? op->p[2] : 1u) >= 64u) {
                x1e_rsum_ctx_t rc = { (const __fp16 *)rt[op->in[0]].ptr, to, op->p[1] ? op->p[1] : 1u,
                                      op->p[2], (op->p[0] == X1E_NPU_RED_MEAN) ? 1u : 0u };
                pool_run_fn((rc.outer >= 4u) ? 4u : 1u, x1e_rsum_worker, &rc);
                break;
            }
            x1e_op_reduce(op, &rt[op->in[0]], to);
            break;

        case X1E_NPU_GOP_GATHER:
            if (op->n_inputs < 2u || op->in[0] >= hdr->n_tensors || op->in[1] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            x1e_op_gather(op, &rt[op->in[0]], &rt[op->in[1]], to);
            break;

        case X1E_NPU_GOP_CMP_SELECT: {
            if (op->n_inputs < 2u || op->in[0] >= hdr->n_tensors || op->in[1] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            const x1e_gtensor_resolved_t *tc = (op->n_inputs >= 3u && op->in[2] < hdr->n_tensors) ? &rt[op->in[2]] : NULL;
            x1e_op_cmp_select(op, &rt[op->in[0]], &rt[op->in[1]], tc, to, pool_run_fn);
            break;
        }

        case X1E_NPU_GOP_PAD:
            if (op->n_inputs < 1u || op->in[0] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            x1e_op_pad(op, &rt[op->in[0]], to, pool_run_fn);
            break;

        case X1E_NPU_GOP_BGRA8_TO_NCHW_F16: {
            if (op->n_inputs < 1u || op->in[0] >= hdr->n_tensors) { exec_rc = -10; goto out_unlock; }
            const x1e_npu_graph_tensor_t *it = &ts[op->in[0]];
            uint32_t iblen = (it->loc == X1E_NPU_TLOC_EXT_BUF) ? pra[it->ext_idx].buf.nLen : rt[op->in[0]].byte_size;
            x1e_op_bgra8_to_nchw_f16(op, &rt[op->in[0]], iblen, to, pool_run_fn);
            break;
        }

        default:
            exec_rc = -20;
            goto out_unlock;
        }
        if (prof_on && oi < 1024u) {
            g_x1e_prof_op_us[oi] = (uint32_t)(HAP_perf_get_time_us() - t_op0);
        }
    }
    if (prof_on) {
        g_x1e_prof_total_us = (uint32_t)(HAP_perf_get_time_us() - t_graph0);
    }

out_unlock:
    g_x1e_hmx_held = 0u;
    x1e_hmx_hw_unlock_scoped(graph_hmx_mlrc);
    if (exec_rc != 0) return exec_rc;

    for (uint32_t i = 0u; i < hdr->n_tensors; ++i) {
        if (rt[i].loc == X1E_NPU_TLOC_EXT_BUF && is_written[i] && (ts[i].ext_idx >= 3u || total_buf_args <= 3u)) {
            const size_t fsz = g_exec_flush_bytes[i] ? (size_t)g_exec_flush_bytes[i] : (size_t)rt[i].byte_size;
            l2flush_range(rt[i].ptr, fsz);
        }
    }
    if (prof) {
        prof[hdr->n_ops] = read_pcycles();
        uint32_t n_stamps = hdr->n_ops + 1u;
        if (g_x1e_phase_on) {
            for (int k = 0; k < 8; ++k) prof[hdr->n_ops + 1u + (uint32_t)k] = g_x1e_phase[k];
            g_x1e_phase_on = 0u;
            n_stamps += 8u;
        }
        l2flush_range(prof, 8u * n_stamps);
    }
    return 0;
}

#endif /* X1E_NPU_GRAPH_H */
