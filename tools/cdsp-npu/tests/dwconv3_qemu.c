/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * dwconv3_qemu.c: offline numerics check for the CDSP dwconv3_v2_worker under qemu-hexagon-static.
 *
 * Builds the real skel source (npu_skel.c) into a freestanding Linux/Hexagon ELF, runs
 * dwconv3_v2_worker for tid 0..3 sequentially, and compares against a scalar float reference.
 * Exit code 0 = all cases pass. See run-dwconv3-qemu.sh.
 */
/*
 * QEMU 11.1 implements integer HVX but not the v68+ floating ops (qf32/qf16/hf vmpy, vadd, vconv,
 * vmax/vmin raise SIGILL). Replace exactly those intrinsics with per-lane IEEE fp32 software
 * versions. Shuffles (vdeal / valign / vlalign / vmux / masked loads) still run on QEMU's real
 * integer HVX, which is the logic under test. qf32 lanes here hold plain IEEE fp32 bits.
 */
#include <hexagon_types.h>
#include <hvx_hexagon_protos.h>
#include <stdint.h>

/* Cascade test: scalar stand-in for the HMX GEMM (row-major A[M,K], B[K,N] with ldb, C with ldc;
 * per-row bias added in fp16 like the HMX unpack, then act). Declared here, defined after the include. */
typedef void (*emu_pool_fn_t)(uint32_t, void (*)(uint32_t, uint32_t, void *), void *);
static int emu_gemm_ld(uint8_t *vb, uint32_t cap, emu_pool_fn_t pool, uint32_t M, uint32_t N, uint32_t K, uint32_t flags,
                       const __fp16 *A, const __fp16 *B, const __fp16 *bias, uint32_t bpr, __fp16 *C,
                       uint32_t rh, uint32_t rw, uint32_t ldb, uint32_t ldc);
#define X1E_CASCADE_GEMM emu_gemm_ld

typedef union { HVX_Vector v; __fp16 h[64]; float f[32]; uint32_t u[32]; } emu_vec_t;

static __attribute__((noinline)) HVX_VectorPair emu_vmpy_qf32_hf(HVX_Vector a, HVX_Vector b) {
    emu_vec_t A, B, E, O; A.v = a; B.v = b;
    for (int i = 0; i < 32; ++i) { E.f[i] = (float)A.h[2 * i] * (float)B.h[2 * i]; O.f[i] = (float)A.h[2 * i + 1] * (float)B.h[2 * i + 1]; }
    return Q6_W_vcombine_VV(O.v, E.v); /* hi = odd lanes, lo = even lanes */
}
static __attribute__((noinline)) HVX_Vector emu_vadd_f32(HVX_Vector a, HVX_Vector b) {
    emu_vec_t A, B, R; A.v = a; B.v = b;
    for (int i = 0; i < 32; ++i) R.f[i] = A.f[i] + B.f[i];
    return R.v;
}
static __attribute__((noinline)) HVX_Vector emu_vconv_hf_qf32(HVX_VectorPair w) {
    emu_vec_t E, O, R; E.v = Q6_V_lo_W(w); O.v = Q6_V_hi_W(w);
    for (int i = 0; i < 32; ++i) { R.h[2 * i] = (__fp16)E.f[i]; R.h[2 * i + 1] = (__fp16)O.f[i]; }
    return R.v;
}
static __attribute__((noinline)) HVX_Vector emu_hf_minmax(HVX_Vector a, HVX_Vector b, int is_max) {
    emu_vec_t A, B, R; A.v = a; B.v = b;
    for (int i = 0; i < 64; ++i) { float x = (float)A.h[i], y = (float)B.h[i]; R.h[i] = (__fp16)((is_max ? x > y : x < y) ? x : y); }
    return R.v;
}
static __attribute__((noinline)) HVX_Vector emu_vadd_hf(HVX_Vector a, HVX_Vector b) {
    emu_vec_t A, B, R; A.v = a; B.v = b;
    for (int i = 0; i < 64; ++i) R.h[i] = (__fp16)((float)A.h[i] + (float)B.h[i]);
    return R.v;
}
static __attribute__((noinline)) HVX_Vector emu_sf_bin(HVX_Vector a, HVX_Vector b, int op) {
    emu_vec_t A, B, R; A.v = a; B.v = b;
    for (int i = 0; i < 32; ++i) {
        float x = A.f[i], y = B.f[i];
        R.f[i] = (op == 0) ? x * y : (op == 1) ? x - y : (op == 2) ? (x < y ? x : y) : (x > y ? x : y);
    }
    return R.v;
}
#undef Q6_Vqf32_vmpy_VsfVsf
#undef Q6_Vqf32_vsub_VsfVsf
#undef Q6_Vsf_vmin_VsfVsf
#undef Q6_Vsf_vmax_VsfVsf
#define Q6_Vqf32_vmpy_VsfVsf(a, b)     emu_sf_bin((a), (b), 0)
#define Q6_Vqf32_vsub_VsfVsf(a, b)     emu_sf_bin((a), (b), 1)
#define Q6_Vsf_vmin_VsfVsf(a, b)       emu_sf_bin((a), (b), 2)
#define Q6_Vsf_vmax_VsfVsf(a, b)       emu_sf_bin((a), (b), 3)
#undef Q6_Wqf32_vmpy_VhfVhf
#undef Q6_Vqf32_vadd_Vqf32Vqf32
#undef Q6_Vqf32_vadd_VsfVsf
#undef Q6_Vsf_equals_Vqf32
#undef Q6_Vhf_equals_Wqf32
#undef Q6_Vhf_vmax_VhfVhf
#undef Q6_Vhf_vmin_VhfVhf
#undef Q6_Vqf16_vadd_VhfVhf
#undef Q6_Vhf_equals_Vqf16
#define Q6_Wqf32_vmpy_VhfVhf(a, b)     emu_vmpy_qf32_hf((a), (b))
#define Q6_Vqf32_vadd_Vqf32Vqf32(a, b) emu_vadd_f32((a), (b))
#define Q6_Vqf32_vadd_VsfVsf(a, b)     emu_vadd_f32((a), (b))
#define Q6_Vsf_equals_Vqf32(a)         (a)
#define Q6_Vhf_equals_Wqf32(w)         emu_vconv_hf_qf32((w))
#define Q6_Vhf_vmax_VhfVhf(a, b)       emu_hf_minmax((a), (b), 1)
#define Q6_Vhf_vmin_VhfVhf(a, b)       emu_hf_minmax((a), (b), 0)
#define Q6_Vqf16_vadd_VhfVhf(a, b)     emu_vadd_hf((a), (b))
#define Q6_Vhf_equals_Vqf16(a)         (a)

#include "hmx_qemu.h"

#define main x1e_unused_main
#include "../npu_skel.c"
#undef main

/* ---------------- freestanding runtime ---------------- */
static long sys3(long n, long a, long b, long c) {
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r6 __asm__("r6") = n;
    __asm__ volatile("trap0(#1)" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r6) : "memory");
    return r0;
}
static void out_str(const char *s) { long n = 0; while (s[n]) ++n; sys3(64, 1, (long)s, n); }
static void out_u(uint32_t v) {
    char b[12]; int i = 11; b[i] = 0;
    do { b[--i] = (char)('0' + v % 10u); v /= 10u; } while (v);
    out_str(&b[i]);
}
static void out_milli(float v) { /* prints v with 4 decimals */
    if (v < 0) { out_str("-"); v = -v; }
    uint32_t ip = (uint32_t)v, fp = (uint32_t)((v - (float)ip) * 10000.0f);
    out_u(ip); out_str(".");
    if (fp < 1000u) out_str("0"); if (fp < 100u) out_str("0"); if (fp < 10u) out_str("0");
    out_u(fp);
}

uint32_t __hexagon_udivsi3(uint32_t n, uint32_t d) {
    uint32_t q = 0, r = 0;
    for (int i = 31; i >= 0; --i) { r = (r << 1) | ((n >> i) & 1u); if (r >= d) { r -= d; q |= 1u << i; } }
    return q;
}
uint32_t __hexagon_umodsi3(uint32_t n, uint32_t d) {
    uint32_t r = 0;
    for (int i = 31; i >= 0; --i) { r = (r << 1) | ((n >> i) & 1u); if (r >= d) r -= d; }
    return r;
}
float __extendhfsf2(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu, f;
    if (e == 0u) {
        if (m == 0u) f = s;
        else { e = 113u; while (!(m & 0x400u)) { m <<= 1; --e; } m &= 0x3FFu; f = s | (e << 23) | (m << 13); }
    } else if (e == 31u) f = s | 0x7F800000u | (m << 13);
    else f = s | ((e + 112u) << 23) | (m << 13);
    float r; __builtin_memcpy(&r, &f, 4); return r;
}
uint16_t __truncsfhf2(float x) {
    uint32_t f; __builtin_memcpy(&f, &x, 4);
    uint32_t s = (f >> 16) & 0x8000u; int32_t e = (int32_t)((f >> 23) & 0xFFu) - 112; uint32_t m = f & 0x7FFFFFu;
    if (((f >> 23) & 0xFFu) == 0xFFu) return (uint16_t)(s | 0x7C00u | (m ? 0x200u : 0u));
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    if (e <= 0) {
        if (e < -10) return (uint16_t)s;
        m |= 0x800000u; uint32_t sh = (uint32_t)(14 - e), hm = m >> sh, rem = m & ((1u << sh) - 1u), half = 1u << (sh - 1u);
        if (rem > half || (rem == half && (hm & 1u))) ++hm;
        return (uint16_t)(s | hm);
    }
    uint32_t hm = m >> 13, rem = m & 0x1FFFu;
    uint32_t r = s | ((uint32_t)e << 10) | hm;
    if (rem > 0x1000u || (rem == 0x1000u && (hm & 1u))) ++r;
    return (uint16_t)r;
}
float __hexagon_divsf3(float a, float b) { /* only reachable from unused code paths; Newton reciprocal */
    uint32_t bi; __builtin_memcpy(&bi, &b, 4); bi = 0x7EF311C7u - bi; float x; __builtin_memcpy(&x, &bi, 4);
    for (int i = 0; i < 4; ++i) x = x * (2.0f - b * x);
    return a * x;
}

/* ---------------- test ---------------- */
#define MAXE (64u * 330u * 330u)
static __fp16 g_in[MAXE] __attribute__((aligned(128)));
static __fp16 g_out[MAXE] __attribute__((aligned(128)));
static __fp16 g_wt[64u * 9u] __attribute__((aligned(128)));
static __fp16 g_bias[64u] __attribute__((aligned(128)));
static uint8_t g_stage[1536u * 1024u] __attribute__((aligned(128)));
static uint32_t g_stage_bytes = 0u; /* 0 = staging off (legacy paths) */
static uint32_t g_rng = 12345u;
static float rnd(void) { g_rng = g_rng * 1664525u + 1013904223u; return (float)((g_rng >> 8) & 0xFFFFu) / 32768.0f - 1.0f; }

/* Ho_x/Wo_x != 0: explicit output shape (compiler's folded bottom/right pad: taps past H/W read as zero) */
static int run_case_x(uint32_t C, uint32_t H, uint32_t W, uint32_t s, uint32_t pad, uint32_t act, int with_bias,
                      uint32_t Ho_x, uint32_t Wo_x) {
    const uint32_t Ho = Ho_x ? Ho_x : (H + 2u * pad - 3u) / s + 1u, Wo = Wo_x ? Wo_x : (W + 2u * pad - 3u) / s + 1u;
    for (uint32_t i = 0; i < C * H * W; ++i) g_in[i] = (__fp16)rnd();
    for (uint32_t i = 0; i < C * 9u; ++i) g_wt[i] = (__fp16)(rnd() * 0.5f);
    for (uint32_t i = 0; i < C; ++i) g_bias[i] = (__fp16)(rnd() * 0.25f);
    for (uint32_t i = 0; i < C * Ho * Wo; ++i) g_out[i] = (__fp16)1234.0f;
    dwconv3_v2_ctx_t ctx = { C, H, W, s, pad, act, Ho, Wo, 0u, 1u, g_in, g_wt, with_bias ? g_bias : 0, g_out,
                             g_stage_bytes ? g_stage : 0, g_stage_bytes };
    /* poison the staging area so stale/unzeroed reads show up */
    for (uint32_t i = 0; i < g_stage_bytes; i += 2u) *(uint16_t *)(g_stage + i) = 0x7C01u; /* fp16 NaN */
    const uint32_t staged_rb = dw_stage_band_rows(&ctx, 4u);
    for (uint32_t t = 0; t < 4u; ++t) dwconv3_v2_worker(t, 4u, &ctx);
    float max_err = 0.0f; uint32_t bad = 0;
    for (uint32_t c = 0; c < C; ++c)
        for (uint32_t oh = 0; oh < Ho; ++oh)
            for (uint32_t ow = 0; ow < Wo; ++ow) {
                float acc = with_bias ? (float)g_bias[c] : 0.0f;
                for (uint32_t kh = 0; kh < 3u; ++kh)
                    for (uint32_t kw = 0; kw < 3u; ++kw) {
                        int32_t ih = (int32_t)(oh * s + kh) - (int32_t)pad, iw = (int32_t)(ow * s + kw) - (int32_t)pad;
                        if (ih < 0 || iw < 0 || (uint32_t)ih >= H || (uint32_t)iw >= W) continue;
                        acc += (float)g_in[(c * H + (uint32_t)ih) * W + (uint32_t)iw] * (float)g_wt[c * 9u + kh * 3u + kw];
                    }
                if (act == X1E_NPU_ACT_RELU6) acc = acc < 0.0f ? 0.0f : (acc > 6.0f ? 6.0f : acc);
                else if (act == X1E_NPU_ACT_RELU) acc = acc < 0.0f ? 0.0f : acc;
                float got = (float)g_out[(c * Ho + oh) * Wo + ow];
                float d = got - acc; if (d < 0) d = -d;
                float tol = 0.01f + 0.004f * (acc < 0 ? -acc : acc);
                if (d > max_err) max_err = d;
                if (!(d <= tol)) ++bad;
            }
    out_str(bad ? "FAIL " : "ok   ");
    out_str("C="); out_u(C); out_str(" H="); out_u(H); out_str(" W="); out_u(W); out_str(" s="); out_u(s);
    out_str(" pad="); out_u(pad); out_str(" act="); out_u(act); out_str(" bias="); out_u((uint32_t)with_bias);
    out_str(" -> "); out_u(Ho); out_str("x"); out_u(Wo); out_str(" max_err="); out_milli(max_err);
    out_str(" bad="); out_u(bad);
    if (g_stage_bytes) { out_str(" stage="); out_u(g_stage_bytes >> 10); out_str("K rb="); out_u(staged_rb); }
    out_str("\n");
    return bad ? 1 : 0;
}
static int run_case(uint32_t C, uint32_t H, uint32_t W, uint32_t s, uint32_t pad, uint32_t act, int with_bias) {
    return run_case_x(C, H, W, s, pad, act, with_bias, 0u, 0u);
}


/* ---------------- cross-layer cascade ---------------- */
uint64_t HAP_perf_get_time_us(void) { return 0u; }
void *memset(void *d, int c, unsigned long n) { uint8_t *p = (uint8_t *)d; while (n--) *p++ = (uint8_t)c; return d; }
void *memcpy(void *d, const void *s, unsigned long n) { uint8_t *p = (uint8_t *)d; const uint8_t *q = (const uint8_t *)s; while (n--) *p++ = *q++; return d; }
static int emu_gemm_ld(uint8_t *vb, uint32_t cap, emu_pool_fn_t pool, uint32_t M, uint32_t N, uint32_t K, uint32_t flags,
                       const __fp16 *A, const __fp16 *B, const __fp16 *bias, uint32_t bpr, __fp16 *C,
                       uint32_t rh, uint32_t rw, uint32_t ldb, uint32_t ldc) {
    (void)vb; (void)cap; (void)pool; (void)bpr; (void)rh; (void)rw;
    const uint32_t act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;
    if (ldb < N || ldc < N) return -3;
    for (uint32_t m = 0; m < M; ++m)
        for (uint32_t n = 0; n < N; ++n) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < K; ++k) acc += (float)A[m * K + k] * (float)B[(size_t)k * ldb + n];
            __fp16 h = (__fp16)acc;
            if (bias) h = (__fp16)((float)h + (float)bias[m]);
            float v = (float)h;
            if (act == X1E_NPU_ACT_RELU6) v = v < 0.0f ? 0.0f : (v > 6.0f ? 6.0f : v);
            else if (act == X1E_NPU_ACT_RELU) v = v < 0.0f ? 0.0f : v;
            C[(size_t)m * ldc + n] = (__fp16)v;
        }
    return 0;
}
static void emu_pool(uint32_t nt, void (*fn)(uint32_t, uint32_t, void *), void *ctx) {
    for (uint32_t t = 0; t < nt; ++t) fn(t, nt, ctx);
}

#define CX_MAX   (16u * 100u * 200u)
#define CM_MAX   (48u * 100u * 200u)
static __fp16 c_x[CX_MAX] __attribute__((aligned(128)));
static __fp16 c_mid[CM_MAX] __attribute__((aligned(128)));
static __fp16 c_dwo[CM_MAX] __attribute__((aligned(128)));
static __fp16 c_yref[CM_MAX] __attribute__((aligned(128)));
static __fp16 c_y[CM_MAX] __attribute__((aligned(128)));
static __fp16 c_poison[CM_MAX] __attribute__((aligned(128)));
static __fp16 c_wpre[48u * 16u], c_bpre[48u], c_wdw[48u * 9u], c_bdw[48u], c_wpost[48u * 48u], c_bpost[48u];
static uint8_t c_vtcm[3u * 1024u * 1024u] __attribute__((aligned(4096)));

/* pre: Cin->C 1x1 (Cin=0: none), DW3 (s, pad, explicit Ho/Wo), post: C->Co 1x1 (Co=0: none) */
static int run_cascade(uint32_t Cin, uint32_t C, uint32_t Co, uint32_t H, uint32_t W, uint32_t s, uint32_t pad,
                       uint32_t Ho_x, uint32_t Wo_x, uint32_t scratch_cap) {
    const uint32_t Ho = Ho_x ? Ho_x : (H + 2u * pad - 3u) / s + 1u, Wo = Wo_x ? Wo_x : (W + 2u * pad - 3u) / s + 1u;
    const uint32_t HW = H * W, HWo = Ho * Wo;
    const __fp16 *dw_src = c_mid;
    for (uint32_t i = 0; i < (Cin ? Cin : C) * HW; ++i) (Cin ? c_x : c_mid)[i] = (__fp16)rnd();
    for (uint32_t i = 0; i < C * 16u; ++i) c_wpre[i] = (__fp16)(rnd() * 0.5f);
    for (uint32_t i = 0; i < C * 9u; ++i) c_wdw[i] = (__fp16)(rnd() * 0.5f);
    for (uint32_t i = 0; i < 48u * 48u; ++i) c_wpost[i] = (__fp16)(rnd() * 0.25f);
    for (uint32_t i = 0; i < 48u; ++i) { c_bpre[i] = (__fp16)(rnd() * 0.25f); c_bdw[i] = (__fp16)(rnd() * 0.25f); c_bpost[i] = (__fp16)(rnd() * 0.25f); }
    /* reference: op by op */
    if (Cin) emu_gemm_ld(0, 0, emu_pool, C, HW, Cin, X1E_NPU_FLAG_WITH_ACT(X1E_NPU_ACT_RELU6), c_wpre, c_x, c_bpre, 1u, c_mid, 1u, HW, HW, HW);
    dwconv3_v2_ctx_t rc = { C, H, W, s, pad, X1E_NPU_ACT_RELU6, Ho, Wo, 0u, 1u, dw_src, c_wdw, c_bdw, c_dwo };
    for (uint32_t t = 0; t < 4u; ++t) dwconv3_v2_worker(t, 4u, &rc);
    const __fp16 *ref = c_dwo;
    uint32_t n_out = C * HWo;
    if (Co) {
        emu_gemm_ld(0, 0, emu_pool, Co, HWo, C, 0u, c_wpost, c_dwo, c_bpost, 1u, c_yref, 1u, HWo, HWo, HWo);
        ref = c_yref; n_out = Co * HWo;
    } else {
        for (uint32_t i = 0; i < n_out; ++i) c_yref[i] = c_dwo[i];
        ref = c_yref;
    }
    /* cascade: intermediates point at NaN poison so any stray read/write shows */
    for (uint32_t i = 0; i < CM_MAX; ++i) { c_poison[i] = (__fp16)0.0f; *(uint16_t *)&c_poison[i] = 0x7E00u; c_y[i] = (__fp16)1234.0f; }
    for (uint32_t i = 0; i < sizeof(c_vtcm); i += 2u) *(uint16_t *)(c_vtcm + i) = 0x7C01u;
    x1e_gtensor_resolved_t rt[10];
    for (int i = 0; i < 10; ++i) { rt[i].ptr = 0; rt[i].loc = 0; rt[i].dtype = X1E_NPU_DTYPE_FP16; rt[i].byte_size = 0x7FFFFFFFu; }
    rt[0].ptr = c_x; rt[1].ptr = c_wpre; rt[2].ptr = c_bpre;
    rt[3].ptr = Cin ? (void *)c_poison : (void *)c_mid;          /* DW input */
    rt[4].ptr = c_wdw; rt[5].ptr = c_bdw;
    rt[6].ptr = Co ? (void *)(c_poison + CM_MAX / 2u) : (void *)c_y;  /* DW output */
    rt[7].ptr = c_wpost; rt[8].ptr = c_bpost; rt[9].ptr = c_y;
    x1e_npu_graph_op_t ops[3];
    __builtin_memset(ops, 0, sizeof(ops));
    uint32_t n = 0;
    if (Cin) {
        x1e_npu_graph_op_t *o = &ops[n++];
        o->opcode = X1E_NPU_GOP_CONV2D_F16; o->act = X1E_NPU_ACT_RELU6; o->n_inputs = 3; o->in[0] = 0; o->in[1] = 1; o->in[2] = 2; o->out = 3;
        o->p[0] = 1; o->p[1] = Cin; o->p[2] = H; o->p[3] = W; o->p[4] = C; o->p[5] = 1; o->p[6] = 1; o->p[7] = 1; o->p[8] = 1; o->p[11] = 1;
    }
    {
        x1e_npu_graph_op_t *o = &ops[n++];
        o->opcode = X1E_NPU_GOP_DWCONV3_F16; o->act = X1E_NPU_ACT_RELU6; o->n_inputs = 3; o->in[0] = 3; o->in[1] = 4; o->in[2] = 5; o->out = 6;
        o->p[0] = C; o->p[1] = H; o->p[2] = W; o->p[3] = s; o->p[4] = pad; o->p[5] = Ho; o->p[6] = Wo; o->p[7] = 1;
    }
    if (Co) {
        x1e_npu_graph_op_t *o = &ops[n++];
        o->opcode = X1E_NPU_GOP_CONV2D_F16; o->act = X1E_NPU_ACT_NONE; o->n_inputs = 3; o->in[0] = 6; o->in[1] = 7; o->in[2] = 8; o->out = 9;
        o->p[0] = 1; o->p[1] = C; o->p[2] = Ho; o->p[3] = Wo; o->p[4] = Co; o->p[5] = 1; o->p[6] = 1; o->p[7] = 1; o->p[8] = 1; o->p[11] = 1;
    }
    ops[0].resv = (uint16_t)(X1E_NPU_OP_RESV_CASCADE_MAGIC | (Cin ? X1E_NPU_OP_RESV_CASCADE_PRE : 0u) | (Co ? X1E_NPU_OP_RESV_CASCADE_POST : 0u));
    uint32_t used = 0;
    const int crc = x1e_exec_dw_cascade(ops, n, 0u, 10u, rt, c_vtcm, scratch_cap, emu_pool, &used, NULL);
    uint32_t bad = 0, exact = 0; float max_err = 0.0f;
    for (uint32_t i = 0; i < n_out; ++i) {
        float r = (float)ref[i], g = (float)c_y[i], d = g - r; if (d < 0) d = -d;
        if (*(uint16_t *)&ref[i] != *(uint16_t *)&c_y[i]) ++exact;
        if (d > max_err) max_err = d;
        if (!(d <= 0.01f + 0.004f * (r < 0 ? -r : r))) ++bad;
    }
    uint32_t touched = 0;
    for (uint32_t i = 0; i < CM_MAX; ++i) if (*(uint16_t *)&c_poison[i] != 0x7E00u) ++touched;
    const int fail = (crc != 0 || used != n || bad || touched);
    out_str(fail ? "FAIL " : "ok   ");
    out_str("cascade pre="); out_u(Cin); out_str(" C="); out_u(C); out_str(" post="); out_u(Co);
    out_str(" "); out_u(H); out_str("x"); out_u(W); out_str(" s="); out_u(s); out_str(" pad="); out_u(pad);
    out_str(" -> "); out_u(Ho); out_str("x"); out_u(Wo); out_str(" cap="); out_u(scratch_cap >> 10);
    out_str("K rc="); out_u((uint32_t)crc); out_str(" max_err="); out_milli(max_err);
    out_str(" bad="); out_u(bad); out_str(" inexact="); out_u(exact); out_str(" poison_touched="); out_u(touched); out_str("\n");
    return fail;
}

static int run_cascades(void) {
    int f = 0;
    const uint32_t small = 640u * 1024u + 200u * 1024u, big = 2600u * 1024u;
    for (int k = 0; k < 2; ++k) {
        const uint32_t cap = k ? big : small;
        f += run_cascade(8u, 32u, 16u, 96u, 130u, 2u, 0u, 48u, 65u, cap);  /* folded-PAD s2, full chain */
        f += run_cascade(8u, 24u, 8u, 70u, 70u, 1u, 1u, 0u, 0u, cap);      /* s1 W<=64 shape */
        f += run_cascade(16u, 48u, 16u, 41u, 150u, 1u, 1u, 0u, 0u, cap);   /* s1 wide */
        f += run_cascade(0u, 32u, 16u, 81u, 81u, 2u, 1u, 0u, 0u, cap);     /* DW + post */
        f += run_cascade(8u, 32u, 0u, 40u, 200u, 1u, 1u, 0u, 0u, cap);     /* pre + DW */
        f += run_cascade(4u, 16u, 8u, 33u, 129u, 2u, 0u, 17u, 65u, cap);   /* odd, folded */
    }
    return f;
}


/* ---------------- NCHW->NHWC transpose + softmax(D=2) ---------------- */
static int run_transpose(uint32_t S, uint32_t C, uint32_t H, uint32_t W) {
    const uint32_t P = H * W, n = S * C * P;
    for (uint32_t i = 0; i < n; ++i) { g_in[i] = (__fp16)rnd(); g_out[i] = (__fp16)1234.0f; }
    g_out[n] = (__fp16)777.0f; /* guard: must survive */
    x1e_gtensor_resolved_t ti, to;
    ti.ptr = g_in; ti.dtype = X1E_NPU_DTYPE_FP16; to.ptr = g_out; to.dtype = X1E_NPU_DTYPE_FP16;
    x1e_npu_graph_op_t op; __builtin_memset(&op, 0, sizeof(op));
    op.p[0] = S; op.p[1] = C; op.p[2] = H; op.p[3] = W; op.p[4] = 0; op.p[5] = 2; op.p[6] = 3; op.p[7] = 1;
    /* mirror of the EXEC_GRAPH dispatch */
    const uint32_t d0 = S, d1 = C, d2 = H, d3 = W;
    if (d1 == 2u || d1 == 4u || d1 == 8u || d1 == 16u) {
        x1e_nc2pc_ctx_t nc = { g_in, g_out, d0, d1, d2 * d3 };
        for (uint32_t t = 0; t < 4u; ++t) x1e_nc2pc_pow2_worker(t, 4u, &nc);
    } else {
        const uint32_t m3 = d2 * d3;
        x1e_transpose_ctx_t tm = { &ti, &to, { d0, d1, 1u, m3 }, { 0u, 2u, 3u, 1u }, { m3 * d1, m3 * d1, d1, 1u } };
        for (uint32_t t = 0; t < 4u; ++t) x1e_transpose_worker(t, 4u, &tm);
    }
    uint32_t bad = 0;
    for (uint32_t s = 0; s < S; ++s)
        for (uint32_t c = 0; c < C; ++c)
            for (uint32_t q = 0; q < P; ++q)
                if (*(uint16_t *)&g_out[(s * P + q) * C + c] != *(uint16_t *)&g_in[(s * C + c) * P + q]) ++bad;
    if ((float)g_out[n] != 777.0f) ++bad;
    out_str(bad ? "FAIL " : "ok   "); out_str("transpose S="); out_u(S); out_str(" C="); out_u(C);
    out_str(" "); out_u(H); out_str("x"); out_u(W); out_str(" bad="); out_u(bad); out_str("\n");
    return bad ? 1 : 0;
}

static int run_softmax2(uint32_t R) {
    for (uint32_t i = 0; i < 2u * R; ++i) { g_in[i] = (__fp16)(rnd() * 12.0f); g_out[i] = (__fp16)1234.0f; }
    if (R > 3u) { g_in[0] = (__fp16)11.0f; g_in[1] = (__fp16)-11.0f; g_in[2] = (__fp16)3.0f; g_in[3] = (__fp16)3.0f; }
    x1e_gtensor_resolved_t ti, to;
    ti.ptr = g_in; ti.dtype = X1E_NPU_DTYPE_FP16; to.ptr = g_out; to.dtype = X1E_NPU_DTYPE_FP16;
    x1e_softmax_ctx_t sc = { &ti, &to, 2u, R, 1u };
    for (uint32_t t = 0; t < 4u; ++t) x1e_softmax2_worker(t, 4u, &sc);
    uint32_t bad = 0; float max_err = 0.0f;
    for (uint32_t r = 0; r < R; ++r) {
        const float a = (float)g_in[2 * r], b = (float)g_in[2 * r + 1];
        const float mx = a > b ? a : b;
        /* exp via repeated squaring-free series is not available freestanding: use 2^x identity through the
         * skel's scalar helper (already validated on device) only as a cross-check of the HVX path */
        const float ea = x1e_fast_expf(a - mx), eb = x1e_fast_expf(b - mx);
        const float ra = ea / (ea + eb), rb = eb / (ea + eb);
        const float da = (float)g_out[2 * r] - ra, db = (float)g_out[2 * r + 1] - rb;
        const float e = (da < 0 ? -da : da) > (db < 0 ? -db : db) ? (da < 0 ? -da : da) : (db < 0 ? -db : db);
        if (e > max_err) max_err = e;
        if (!(e <= 2e-3f)) ++bad;
    }
    out_str(bad ? "FAIL " : "ok   "); out_str("softmax2 R="); out_u(R); out_str(" max_err="); out_milli(max_err);
    out_str(" bad="); out_u(bad); out_str("\n");
    return bad ? 1 : 0;
}

static int run_all(void) {
    int fails = 0;
    /* Face Tracking stride-2 shapes after the PAD op (odd sizes, pad=0) */
    fails += run_case(8u, 321u, 321u, 2u, 0u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(8u, 161u, 161u, 2u, 0u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(8u, 81u, 81u, 2u, 0u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(8u, 41u, 41u, 2u, 0u, X1E_NPU_ACT_RELU6, 1);
    /* pad=0 edge cases: even sizes, W in (64,128], > 128, no bias/act */
    fails += run_case(4u, 20u, 130u, 2u, 0u, X1E_NPU_ACT_NONE, 0);
    fails += run_case(4u, 17u, 129u, 2u, 0u, X1E_NPU_ACT_NONE, 1);
    fails += run_case(4u, 9u, 257u, 2u, 0u, X1E_NPU_ACT_RELU, 1);
    fails += run_case(4u, 8u, 7u, 2u, 0u, X1E_NPU_ACT_NONE, 1);
    /* Folded PAD (NM_V2_NPU_PADFOLD): unpadded even input, explicit Ho/Wo = ceil(H/2) */
    fails += run_case_x(8u, 320u, 320u, 2u, 0u, X1E_NPU_ACT_RELU6, 1, 160u, 160u);
    fails += run_case_x(8u, 160u, 160u, 2u, 0u, X1E_NPU_ACT_RELU6, 1, 80u, 80u);
    fails += run_case_x(8u, 80u, 80u, 2u, 0u, X1E_NPU_ACT_RELU6, 1, 40u, 40u);
    fails += run_case_x(8u, 40u, 40u, 2u, 0u, X1E_NPU_ACT_RELU6, 1, 20u, 20u);
    fails += run_case_x(4u, 21u, 129u, 2u, 0u, X1E_NPU_ACT_NONE, 0, 11u, 65u); /* odd + only bottom/right */
    /* pad=1 regression (existing fast path) */
    fails += run_case(8u, 160u, 160u, 2u, 1u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(4u, 33u, 131u, 2u, 1u, X1E_NPU_ACT_NONE, 0);
    /* stride-1 regression */
    fails += run_case(8u, 40u, 40u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    /* Face Tracking stride-1 large maps (W > 64: staged path) */
    fails += run_case(4u, 320u, 320u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(4u, 160u, 160u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(8u, 80u, 80u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(4u, 23u, 129u, 1u, 0u, X1E_NPU_ACT_NONE, 1);   /* VALID s1 */
    fails += run_case(4u, 9u, 200u, 1u, 1u, X1E_NPU_ACT_RELU, 0);
    /* small-map per-channel path (W <= 64, 2 rows per step): odd/even H, H = 1/2, W = 64/17 */
    fails += run_case(8u, 41u, 40u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(4u, 1u, 30u, 1u, 1u, X1E_NPU_ACT_NONE, 1);
    fails += run_case(4u, 2u, 64u, 1u, 1u, X1E_NPU_ACT_RELU, 1);
    fails += run_case(6u, 7u, 17u, 1u, 1u, X1E_NPU_ACT_NONE, 0);
    fails += run_case(4u, 64u, 64u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    fails += run_case(4u, 20u, 20u, 1u, 1u, X1E_NPU_ACT_RELU6, 1);
    return fails;
}

#include "gemm_qemu.h"
#include "activation_qemu.h"

void _start(void) {
    int fails = 0;
    out_str("== legacy (no staging)\n");
    g_stage_bytes = 0u;          fails += run_all();
    out_str("== staged, 64K (many bands)\n");
    g_stage_bytes = 64u * 1024u; fails += run_all();
    out_str("== staged, 1.5M (whole planes)\n");
    g_stage_bytes = 1536u * 1024u; fails += run_all();
    out_str("== transpose / softmax2\n");
    fails += run_transpose(1u, 4u, 80u, 80u);
    fails += run_transpose(1u, 8u, 80u, 80u);
    fails += run_transpose(1u, 20u, 80u, 80u);
    fails += run_transpose(1u, 8u, 20u, 20u);
    fails += run_transpose(2u, 16u, 7u, 13u);
    fails += run_transpose(1u, 2u, 3u, 5u);
    fails += run_transpose(1u, 20u, 9u, 11u);
    fails += run_softmax2(12800u);
    fails += run_softmax2(800u);
    fails += run_softmax2(130u);
    out_str("== cross-layer cascade\n");
    fails += run_cascades();
    fails += run_gemms();
    fails += run_activations();
    out_str(fails ? "RESULT FAIL\n" : "RESULT PASS\n");
    sys3(93, fails, 0, 0);
    for (;;) {}
}
