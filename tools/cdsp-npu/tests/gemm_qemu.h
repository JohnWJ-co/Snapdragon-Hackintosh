/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#define VTCM_BYTES (8u << 20)
static uint8_t scratch[VTCM_BYTES + 128] __attribute__((aligned(4u << 20)));
static __fp16 weights[1024 * 1024] __attribute__((aligned(128)));

static int gemm_result(const char *name, unsigned n, unsigned flags, int rc, unsigned bad) {
    bad += packet_errors;
    packet_errors = 0;
    out_str(rc || bad ? "FAIL " : "ok   ");
    out_str(name); out_str(" N="); out_u(n); out_str(" f="); out_u(flags);
    out_str(" bad="); out_u(bad); out_str(" rc="); out_u(rc); out_str("\n");
    return rc || bad;
}

static int run_fp16(unsigned n, unsigned trans, unsigned limit) {
    /* Two nonzeros per row touch all K tiles. The odd size also exercises
     * masked stores on unaligned rows. Poison destination and guard bands. */
    unsigned padded = (n + 31) & ~31u;
    unsigned end = X1E_VTCM_SCRATCH_BASE_OFF + 6 * padded * padded;
    if (end > limit) end = limit;
    memset(scratch, 0xa5, end + 128);
    memset(g_in, 0, n * n * 2);
    memset(g_out, 0xff, n * n * 2 + 128);
    for (unsigned i = 0; i < n; ++i) {
        g_in[i * n + i] = 1;
        g_in[i * n + (i + 37) % n] = -2;
        for (unsigned j = 0; j < n; ++j) {
            g_rng = g_rng * 1664525u + 1013904223u;
            weights[trans ? j * n + i : i * n + j] = (__fp16)((int32_t)g_rng >> 24);
        }
    }
    int rc = x1e_hmx_gemm_f16(scratch, limit - X1E_VTCM_SCRATCH_BASE_OFF, emu_pool,
                              n, n, n, trans, g_in, weights, NULL, 0, g_out);
    unsigned bad = 0;
    for (unsigned i = 0; i < n; ++i) {
        unsigned k = (i + 37) % n;
        for (unsigned j = 0; j < n; ++j) {
            float a = weights[trans ? j * n + i : i * n + j];
            float b = weights[trans ? j * n + k : k * n + j];
            bad += (float)g_out[i * n + j] != a - 2 * b;
        }
    }
    for (unsigned i = 0; i < 128; ++i) {
        bad += scratch[end + i] != 0xa5;
        bad += ((uint8_t *)(g_out + n * n))[i] != 0xff;
    }
    return gemm_result(limit == VTCM_BYTES ? "GEMM_FP16 full" : "GEMM_FP16 bounded", n, trans, rc, bad);
}

/* Shrinking 96 columns to 48 instead of 32 reserves 1.5 tiles while
 * both the packer and HMX use two. B then aliases the start of C. */
static int run_tight_scratch(void) {
    enum { M = 64, N = 96, K = 2048, CAP = 512 * 1024 };
    unsigned end = CAP + X1E_VTCM_SCRATCH_BASE_OFF;
    memset(scratch, 0xa5, end + 128);
    memset(g_in, 0, M * K * 2);
    for (unsigned r = 0; r < M; ++r) g_in[r * K + K / 2 + r % 32] = 1;
    for (unsigned i = 0; i < K * N; ++i) weights[i] = (__fp16)(i % 103);
    int rc = x1e_hmx_gemm_f16(scratch, CAP, emu_pool, M, N, K, 0, g_in, weights, NULL, 0, g_out);
    unsigned bad = 0;
    for (unsigned r = 0; r < M; ++r)
        for (unsigned c = 0; c < N; ++c)
            bad += g_out[r * N + c] != weights[(K / 2 + r % 32) * N + c];
    for (unsigned i = 0; i < 128; ++i) bad += scratch[end + i] != 0xa5;
    return gemm_result("GEMM_FP16 tight", N, 0, rc, bad);
}

static int run_q4(void) {
    enum { M = 5, N = 37, K = 512 };
    static float a[M * K] __attribute__((aligned(128))), c[M * N];
    static block_q4_0_t b[N * K / 32];
    for (unsigned i = 0; i < M * K; ++i) a[i] = (int)(i % 17) - 8;
    for (unsigned i = 0; i < N * K / 32; ++i) {
        b[i].d = (i & 1) ? 0.5f : 0.25f;
        for (unsigned j = 0; j < 16; ++j) b[i].qs[j] = (uint8_t)(i * 71 + j * 11);
    }
    gemm_q4_0_ctx_t ctx = { M, N, K, 0, a, b, c };
    for (unsigned i = 0; i < 4; ++i) g_pool.tid_hvx_ok[i] = 1;
    emu_pool(4, gemm_q4_0_worker, &ctx);
    unsigned bad = 0;
    for (unsigned m = 0; m < M; ++m) {
        for (unsigned n = 0; n < N; ++n) {
            float ref = 0;
            for (unsigned k = 0; k < K; ++k) {
                const block_q4_0_t *blk = &b[(n * K + k) / 32];
                int q = (blk->qs[k % 16] >> ((k / 16 & 1) * 4)) & 15;
                ref += a[m * K + k] * (q - 8) * (float)blk->d;
            }
            bad += c[m * N + n] != ref;
        }
    }
    return gemm_result("GEMM_Q4_0", N, 0, 0, bad);
}

/* 32x32 weights are a single 1 KiB tile, an odd number. */
static int run_w8(unsigned trans, unsigned N, unsigned K) {
    enum { M = 35 };
    static uint8_t a[M * 64];
    static int8_t b[64 * 39];
    unsigned flags = trans | (1u << 6);
    for (unsigned i = 0; i < M * K; ++i) a[i] = ((i + i / K) % 4) * 64;
    for (unsigned i = 0; i < K * N; ++i) b[i] = (int)(i % 23) - 11;
    int rc = x1e_hmx_gemm_w8a8(scratch, VTCM_BYTES - X1E_VTCM_SCRATCH_BASE_OFF,
                                M, N, K, flags, a, b, NULL, NULL, g_out);
    unsigned bad = 0;
    for (unsigned m = 0; m < M; ++m) {
        for (unsigned n = 0; n < N; ++n) {
            int ref = 0;
            for (unsigned k = 0; k < K; ++k)
                ref += a[m * K + k] * b[trans ? n * K + k : k * N + n];
            bad += (float)g_out[m * N + n] != (float)(__fp16)ref;
        }
    }
    return gemm_result("GEMM_W8A8", N, flags, rc, bad);
}

static int run_gemms(void) {
    int fails = run_q4();
    fails += run_tight_scratch();
    const unsigned sizes[] = { 257, 320, 512, 1024 };
    for (unsigned trans = 0; trans < 2; ++trans) {
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
            fails += run_fp16(sizes[i], trans, X1E_VTCM_ARENA_BASE_OFF);
        fails += run_fp16(1024, trans, VTCM_BYTES);
        fails += run_w8(trans, 39, 64);
        fails += run_w8(trans, 32, 32);
    }
    return fails;
}
