/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * X1EMpsGraphNpuCompiler.hpp: Whole-graph MPSGraph -> Hexagon EXEC_GRAPH compiler
 * and runtime executor with first-run DualCheck verification for NativeAdrenoMetalV2.
 */

// Expected to be included inside `namespace x1e_metal_npu` after RecordedGraph & NpuOffloadCtx.

#define X1E_NPU_SKEL_METHOD_EXEC_GRAPH 10u
#define X1E_NPU_GRAPH_MAGIC            0x58314752u

#define X1E_NPU_TLOC_EXT_BUF           0u
#define X1E_NPU_TLOC_VTCM_ARENA        1u

#define X1E_NPU_DTYPE_FP16             0u
#define X1E_NPU_DTYPE_FP32             1u
#define X1E_NPU_DTYPE_HMX_F16_PREPACK  4u
#define X1E_NPU_DTYPE_HMX_TILE_NC      6u

#define X1E_NPU_MEM_STATIC_RO          (1u << 1)
#define X1E_NPU_MEM_DSP_ONLY           (1u << 2)

#define X1E_NPU_ACT_NONE               0u
#define X1E_NPU_ACT_RELU               1u
#define X1E_NPU_ACT_RELU6              2u
#define X1E_NPU_ACT_TANH               7u

#define X1E_NPU_FLAG_NHWC              (1u << 5)
#define X1E_NPU_CONV_FLAG_A_PREPACKED  (1u << 7)
#define X1E_NPU_FLAG_ACT_SHIFT         8u
#define X1E_NPU_FLAG_WITH_ACT(act)     (((uint32_t)(act) & 0xFu) << X1E_NPU_FLAG_ACT_SHIFT)
#define X1E_NPU_CONV_FLAG_IG3          (1u << 15)

#define X1E_NPU_GOP_CONV2D_F16         3u
#define X1E_NPU_GOP_DWCONV3_F16        4u
#define X1E_NPU_GOP_BINARY_EW          5u
#define X1E_NPU_GOP_UNARY_ACT          6u
#define X1E_NPU_GOP_SOFTMAX            8u
#define X1E_NPU_GOP_POOL               9u
#define X1E_NPU_GOP_RESIZE             10u
#define X1E_NPU_GOP_CONCAT             11u
#define X1E_NPU_GOP_RESHAPE_CPY        12u
#define X1E_NPU_GOP_TRANSPOSE          13u
#define X1E_NPU_GOP_PAD                20u

#define X1E_NPU_BIN_ADD                0u
#define X1E_NPU_BIN_SUB                1u
#define X1E_NPU_BIN_MUL                2u
#define X1E_NPU_BIN_DIV                3u
#define X1E_NPU_BIN_MIN                4u

#define X1E_NPU_POOL_AVG               0u
#define X1E_NPU_POOL_MAX               1u
#define X1E_NPU_POOL_GLOBAL_AVG        2u

#define X1E_NPU_PAD_CONST              0u
#define X1E_NPU_PAD_REFLECT            1u
#define X1E_NPU_PAD_REPLICATE          2u

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;
    uint32_t version;
    uint32_t n_tensors;
    uint32_t n_ops;
    uint32_t arena_bytes;
    uint32_t flags;
    uint32_t reserved[2];
} x1e_npu_graph_hdr_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t loc;
    uint16_t dtype;
    uint32_t ext_idx;
    uint32_t byte_offset;
    uint32_t byte_size;
    uint32_t dims[4];
} x1e_npu_graph_tensor_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t opcode;
    uint16_t flags;
    uint16_t act;
    uint16_t n_inputs;
    uint16_t in[4];
    uint16_t out;
    uint16_t resv;
    uint32_t p[12];
} x1e_npu_graph_op_t;

static inline uint16_t f32_to_f16_bits(float v) {
    __fp16 h = (__fp16)v;
    uint16_t b = 0u;
    memcpy(&b, &h, 2u);
    return b;
}

static inline float f16_bits_to_f32(uint16_t b) {
    __fp16 h;
    memcpy(&h, &b, 2u);
    return (float)h;
}

static inline bool verify_npu_enabled() {
    static int sV = -1;
    if (sV < 0) {
        const char *e = getenv("NM_V2_NPU_VERIFY");
        sV = (e && e[0] == '0') ? 0 : 1;
    }
    return sV != 0;
}

static inline bool padfold_enabled() {
    static int sF = -1;
    if (sF < 0) {
        const char *e = getenv("NM_V2_NPU_PADFOLD");
        sF = (e && e[0] == '0') ? 0 : 1;  // default on; NM_V2_NPU_PADFOLD=0 restores explicit PAD ops
    }
    return sF != 0;
}

// Route-2 cross-layer cascade: tag [1x1] -> DWCONV3 -> [1x1] groups for band-by-band VTCM execution on the DSP.
// Default on; NM_V2_NPU_CASCADE=0 disables. Intermediates keep their storage, so an older skel stays correct.
static inline bool cascade_enabled() {
    const char *e = getenv("NM_V2_NPU_CASCADE");
    return !(e && e[0] == '0');
}

static inline bool prof_npu_enabled() {
    static int sP = -1;
    if (sP < 0) {
        const char *e = getenv("NM_V2_NPU_PROF");
        sP = (e && e[0] == '1') ? 1 : 0;
    }
    return sP != 0;
}

static inline void pack_hmx_a_rm_f16(const uint16_t *src, uint32_t M, uint32_t K,
                                     uint32_t src_stride, std::vector<uint16_t> &dst) {
    const uint32_t n_mt = (M + 31u) >> 5;
    const uint32_t n_kt = (K + 31u) >> 5;
    const size_t base = dst.size();
    dst.resize(base + (size_t)n_mt * n_kt * 1024u, 0u);
    uint16_t *out = dst.data() + base;
    for (uint32_t r0 = 0u; r0 < M; r0 += 2u) {
        const uint32_t r_tile = r0 >> 5;
        const uint32_t r_vec  = (r0 >> 1) & 15u;
        const uint16_t *s0 = src + (size_t)r0 * src_stride;
        const uint16_t *s1 = (r0 + 1u < M) ? (src + (size_t)(r0 + 1u) * src_stride) : nullptr;
        for (uint32_t kt = 0u; kt < n_kt; ++kt) {
            uint16_t *tile_vec = out + ((size_t)r_tile * n_kt + kt) * 1024u + r_vec * 64u;
            const uint32_t c0 = kt * 32u;
            const uint32_t rem = (c0 < K) ? std::min<uint32_t>(32u, K - c0) : 0u;
            for (uint32_t c = 0u; c < rem; ++c) {
                tile_vec[c * 2u + 0u] = s0[c0 + c];
                tile_vec[c * 2u + 1u] = s1 ? s1[c0 + c] : 0u;
            }
        }
    }
}

static inline bool try_a_prepack_ig3_conv(uint32_t Nb, uint32_t Ci, uint32_t Hi, uint32_t Wi,
                                          uint32_t Co, uint32_t KH, uint32_t KW,
                                          uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                                          uint32_t Ho, uint32_t Wo, uint32_t groups,
                                          const std::vector<float> &wvals_oihw,
                                          std::vector<uint16_t> &out_packed) {
    if (KH != 3u || KW != 3u || sh != sw || sh != 1u || ph != 1u || pw != 1u) return false;
    if (Nb != 1u || Ho != (Hi + 2u * ph - 3u) / sh + 1u || Wo != (Wi + 2u * pw - 3u) / sw + 1u ||
        Wo == 0u || Wo > 512u || Ho == 0u || groups != 1u) return false;
    if (wvals_oihw.size() != (size_t)Co * Ci * 9u) return false;
    const uint32_t Co_blk = std::min<uint32_t>(Co, 512u);
    const uint32_t Wo_pad = (Wo + 31u) & ~31u;
    const size_t K_pad = ((size_t)Ci * 4u + 31u) & ~(size_t)31u;
    const size_t M_pad = ((size_t)Co_blk + 31u) & ~(size_t)31u;
    const uint32_t buf_len = (Wo_pad * sw + 256u) & ~63u;
    const size_t need_min = (3u * M_pad * K_pad + 3u * (size_t)Wo_pad * K_pad + M_pad * Wo_pad) * 2u +
                            4u * (size_t)buf_len * 2u + 8192u;
    if (need_min > 2600000u) return false;
    const uint32_t Kd = Ci * 4u;
    out_packed.clear();
    std::vector<uint16_t> stage;
    for (uint32_t co0 = 0u; co0 < Co; co0 += Co_blk) {
        const uint32_t co_cur = std::min<uint32_t>(Co_blk, Co - co0);
        for (uint32_t dy = 0u; dy < 3u; ++dy) {
            stage.assign((size_t)co_cur * Kd, 0u);
            for (uint32_t r = 0u; r < co_cur; ++r) {
                uint16_t *sr = stage.data() + (size_t)r * Kd;
                for (uint32_t ic = 0u; ic < Ci; ++ic) {
                    const float *w = wvals_oihw.data() + (((size_t)(co0 + r) * Ci + ic) * 3u + dy) * 3u;
                    for (uint32_t kw = 0u; kw < 3u; ++kw) sr[ic * 4u + kw] = f32_to_f16_bits(w[kw]);
                }
            }
            pack_hmx_a_rm_f16(stage.data(), co_cur, Kd, Kd, out_packed);
        }
    }
    return true;
}

static inline bool try_a_prepack_nchw_conv(uint32_t Nb, uint32_t Ci, uint32_t Hi, uint32_t Wi,
                                           uint32_t Co, uint32_t KH, uint32_t KW,
                                           uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                                           uint32_t Ho, uint32_t Wo, uint32_t groups,
                                           const std::vector<float> &wvals_oihw,
                                           std::vector<uint16_t> &out_packed) {
    if (groups != 1u || Wo == 0u || Ho == 0u || Nb != 1u) return false;
    if (KH == 1u && KW == 1u && sh == 1u && sw == 1u && ph == 0u && pw == 0u) {
        if (Co > 2048u || Ci > 2048u || (Ho * Wo == 1u && Co > 512u)) return false;
        const size_t n_mt = (Co + 31u) >> 5, n_kt = (Ci + 31u) >> 5;
        if ((n_mt * n_kt * 1024u) * 2u > 8u * 1024u * 1024u) return false;
        std::vector<uint16_t> raw(wvals_oihw.size());
        for (size_t i = 0u; i < wvals_oihw.size(); ++i) raw[i] = f32_to_f16_bits(wvals_oihw[i]);
        out_packed.clear();
        pack_hmx_a_rm_f16(raw.data(), Co, Ci, Ci, out_packed);
        return true;
    }
    const uint32_t W_tile = (Wo > 512u) ? 512u : Wo;
    const uint32_t Wo_pad = (W_tile + 31u) & ~31u;
    if (Wo_pad > 512u || Wo_pad == 0u) return false;
    const uint32_t rowpack = ((sw == 1u || sw == 2u) && KW >= 2u) ? 1u : 0u;
    const uint32_t KW_e = rowpack ? (KW + (KW & 1u)) : KW;
    const uint32_t Kg_e = Ci * KH * KW_e;
    const uint32_t Kg_w = Ci * KH * KW;
    const uint32_t buf_len = rowpack ? ((Wo * sw + KW_e + 128u + pw + Wi + 63u) & ~63u) : 0u;
    const uint32_t Co_blk = (Co > 512u) ? 512u : Co;
    const size_t K_pad = ((size_t)Kg_e + 31u) & ~(size_t)31u;
    const size_t M_pad = ((size_t)Co_blk + 31u) & ~(size_t)31u;
    const size_t need_min = (M_pad * K_pad + (size_t)Wo_pad * K_pad + M_pad * Wo_pad) * 2u +
                            K_pad * 8u + 4u * (size_t)buf_len * 2u + 8192u;
    if (need_min > 2600000u) return false;
    std::vector<uint16_t> raw(wvals_oihw.size());
    for (size_t i = 0u; i < wvals_oihw.size(); ++i) raw[i] = f32_to_f16_bits(wvals_oihw[i]);
    out_packed.clear();
    if (KW_e == KW) {
        for (uint32_t co0 = 0u; co0 < Co; co0 += Co_blk) {
            uint32_t co_cur = std::min<uint32_t>(Co_blk, Co - co0);
            pack_hmx_a_rm_f16(raw.data() + (size_t)co0 * Kg_w, co_cur, Kg_e, Kg_w, out_packed);
        }
        return true;
    }
    std::vector<uint16_t> stage;
    for (uint32_t co0 = 0u; co0 < Co; co0 += Co_blk) {
        const uint32_t co_cur = std::min<uint32_t>(Co_blk, Co - co0);
        stage.assign((size_t)co_cur * Kg_e, 0u);
        for (uint32_t r = 0u; r < co_cur; ++r) {
            const uint16_t *wr = raw.data() + (size_t)(co0 + r) * Kg_w;
            uint16_t *sr = stage.data() + (size_t)r * Kg_e;
            for (uint32_t t = 0u; t < Ci * KH; ++t) {
                memcpy(sr + (size_t)t * KW_e, wr + (size_t)t * KW, (size_t)KW * 2u);
            }
        }
        pack_hmx_a_rm_f16(stage.data(), co_cur, Kg_e, Kg_e, out_packed);
    }
    return true;
}

struct CompiledIoSlot {
    uintptr_t tensor_ptr = 0;
    uint32_t dims[4] = {1u, 1u, 1u, 1u}; // original MPSGraph shape (e.g. NHWC [1,H,W,C] or [1,N,D])
    bool is_nchw_conv = false;           // true: NPU buffer is NCHW [1,C,H,W] while Metal buffer is NHWC [1,H,W,C]
    size_t elms = 0;
    x1e_npu_buf_t buf{};
};

enum class NpuRouteState : uint8_t {
    NeedDualCheck = 0,
    NeedGpuWarm   = 1,
    NeedNpuWarm   = 2,
    UseNpu        = 3,
    UseGpu        = 4,
};

static inline bool route_force_npu() {
    static int sF = -1;
    if (sF < 0) {
        const char *e = getenv("NM_V2_NPU_ROUTE");
        sF = (e && strcmp(e, "force") == 0) ? 1 : 0;
    }
    return sF != 0;
}

static inline double route_speedup_ratio() {
    static double sR = -1.0;
    if (sR < 0.0) {
        const char *e = getenv("NM_V2_NPU_SPEEDUP_RATIO");
        double v = (e && e[0]) ? atof(e) : 0.95;
        sR = (v > 0.1 && v <= 2.0) ? v : 0.95;
    }
    return sR;
}

struct CompiledMpsGraph {
    bool failed = false;
    bool compiled = false;
    bool verified = false;
    NpuRouteState route = NpuRouteState::NeedDualCheck;
    double npu_first_ms = 0.0;
    double gpu_warm_ms = 0.0;
    double npu_warm_ms = 0.0;
    uint32_t vtcm_bytes = 0;
    uint32_t ext_bytes = 0;
    uint32_t wt_bytes = 0;
    uint32_t n_ops = 0;
    uint32_t n_cascade = 0;

    x1e_npu_buf_t plan_buf{};
    x1e_npu_buf_t wt_buf{};
    x1e_npu_buf_t scratch_buf{};
    std::vector<CompiledIoSlot> inputs;
    std::vector<CompiledIoSlot> outputs;

    uint64_t npu_calls = 0;
    double npu_sum_ms = 0.0;

    // Per-op profiling snapshot (only filled when NM_V2_NPU_PROF=1)
    std::vector<x1e_npu_graph_op_t> dbg_ops;
    std::vector<x1e_npu_graph_tensor_t> dbg_tensors;

    void release_cdsp_bufs(NpuOffloadCtx & ctx) {
        std::lock_guard<std::mutex> lk(ctx.mu);
        if (!ctx.sess || !ctx.api.free_buf) return;
        for (auto & s : inputs) {
            if (s.buf.buf_id) { ctx.api.free_buf(ctx.sess, &s.buf); memset(&s.buf, 0, sizeof(s.buf)); }
        }
        for (auto & s : outputs) {
            if (s.buf.buf_id) { ctx.api.free_buf(ctx.sess, &s.buf); memset(&s.buf, 0, sizeof(s.buf)); }
        }
        if (scratch_buf.buf_id) { ctx.api.free_buf(ctx.sess, &scratch_buf); memset(&scratch_buf, 0, sizeof(scratch_buf)); }
        if (wt_buf.buf_id) { ctx.api.free_buf(ctx.sess, &wt_buf); memset(&wt_buf, 0, sizeof(wt_buf)); }
        if (plan_buf.buf_id) { ctx.api.free_buf(ctx.sess, &plan_buf); memset(&plan_buf, 0, sizeof(plan_buf)); }
    }

    ~CompiledMpsGraph() {
        release_cdsp_bufs(NpuOffloadCtx::instance());
    }
};

static inline void convert_nhwc_f32_to_nchw_f16(const float *src, uint16_t *dst,
                                                uint32_t N, uint32_t H, uint32_t W, uint32_t C) {
    const size_t hw = (size_t)H * W;
    for (uint32_t n = 0u; n < N; ++n) {
        const float *sn = src + (size_t)n * hw * C;
        uint16_t *dn = dst + (size_t)n * C * hw;
        for (size_t p = 0u; p < hw; ++p) {
            const float *sp = sn + p * C;
            for (uint32_t c = 0u; c < C; ++c) {
                dn[(size_t)c * hw + p] = f32_to_f16_bits(sp[c]);
            }
        }
    }
}

static inline void convert_nchw_f16_to_nhwc_f32(const uint16_t *src, float *dst,
                                                uint32_t N, uint32_t C, uint32_t H, uint32_t W) {
    const size_t hw = (size_t)H * W;
    for (uint32_t n = 0u; n < N; ++n) {
        const uint16_t *sn = src + (size_t)n * C * hw;
        float *dn = dst + (size_t)n * hw * C;
        for (size_t p = 0u; p < hw; ++p) {
            float *dp = dn + p * C;
            for (uint32_t c = 0u; c < C; ++c) {
                dp[c] = f16_bits_to_f32(sn[(size_t)c * hw + p]);
            }
        }
    }
}

static inline bool alloc_cdsp_buf(NpuOffloadCtx & ctx, size_t bytes, uint32_t mflags, x1e_npu_buf_t *out) {
    const size_t sz = std::max<size_t>(4096u, (bytes + 4095u) & ~4095u);
    if (ctx.api.alloc_flags) {
        return ctx.api.alloc_flags(ctx.sess, sz, mflags, out) == 0;
    }
    return ctx.api.alloc(ctx.sess, sz, 0, out) == 0;
}

#define X1E_NPU_CFAIL(fmt, ...) do { \
    if (stats_enabled()) { \
        fprintf(stderr, "[NM-V2-NPU] COMPILE_FAIL GRAPH#%u: " fmt "\n", rec.id, ##__VA_ARGS__); \
        fflush(stderr); \
    } \
    return false; \
} while (0)

static inline bool compile_recorded_graph(RecordedGraph & rec, id feeds, id resultsDict, NpuOffloadCtx & ctx) {
    auto cg = std::make_shared<CompiledMpsGraph>();
    if (rec.ops.empty() || !feeds || !resultsDict) X1E_NPU_CFAIL("empty ops(%zu) or null feeds/results", rec.ops.size());

    // 1. Validate feeds & results MTLBuffers (all must be Shared fp32)
    SEL sAllKeys = sel_registerName("allKeys");
    SEL sCount = sel_registerName("count");
    SEL sObjAtIdx = sel_registerName("objectAtIndex:");
    SEL sObjForKey = sel_registerName("objectForKey:");
    SEL sDt = sel_registerName("dataType");
    SEL sShape = sel_registerName("shape");

    id fkeys = [feeds respondsToSelector:sAllKeys] ? ((id(*)(id, SEL))objc_msgSend)(feeds, sAllKeys) : nil;
    id rkeys = [resultsDict respondsToSelector:sAllKeys] ? ((id(*)(id, SEL))objc_msgSend)(resultsDict, sAllKeys) : nil;
    const NSUInteger nf = fkeys ? ((NSUInteger(*)(id, SEL))objc_msgSend)(fkeys, sCount) : 0u;
    const NSUInteger nr = rkeys ? ((NSUInteger(*)(id, SEL))objc_msgSend)(rkeys, sCount) : 0u;
    if (nf == 0u || nr == 0u) X1E_NPU_CFAIL("nf=%lu nr=%lu", (unsigned long)nf, (unsigned long)nr);

    std::unordered_map<uintptr_t, uint32_t> feed_slot_idx;
    std::unordered_map<uintptr_t, uint32_t> result_slot_idx;
    for (NSUInteger i = 0; i < nf; ++i) {
        id ft = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(fkeys, sObjAtIdx, i);
        id fd = ((id(*)(id, SEL, id))objc_msgSend)(feeds, sObjForKey, ft);
        id<MTLBuffer> buf = fd ? objc_getAssociatedObject(fd, &kTensorDataBufAssocKey) : nil;
        uint32_t dt = [ft respondsToSelector:sDt] ? ((uint32_t(*)(id, SEL))objc_msgSend)(ft, sDt) : 0u;
        if (!buf || buf.storageMode != MTLStorageModeShared || dt != 0x10000020u) X1E_NPU_CFAIL("feed buf=%p storage=%lu dt=0x%x", (__bridge void *)buf, buf ? (unsigned long)buf.storageMode : 99ul, dt);
        auto sh = [ft respondsToSelector:sShape] ? mps_shape_vec(((id(*)(id, SEL))objc_msgSend)(ft, sShape)) : std::vector<int64_t>{};
        if (sh.empty() || sh.size() > 4u) return false;
        CompiledIoSlot slot{};
        slot.tensor_ptr = (uintptr_t)(__bridge void *)ft;
        size_t elms = 1u;
        for (size_t k = 0; k < sh.size(); ++k) {
            if (sh[k] <= 0) return false;
            slot.dims[k] = (uint32_t)sh[k];
            elms *= (size_t)sh[k];
        }
        slot.elms = elms;
        slot.is_nchw_conv = (sh.size() == 4u && sh[0] == 1);
        if (buf.length < elms * 4u) return false;
        feed_slot_idx[slot.tensor_ptr] = (uint32_t)cg->inputs.size();
        cg->inputs.push_back(slot);
    }
    for (NSUInteger i = 0; i < nr; ++i) {
        id rt = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(rkeys, sObjAtIdx, i);
        id rd = ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, rt);
        id<MTLBuffer> buf = rd ? objc_getAssociatedObject(rd, &kTensorDataBufAssocKey) : nil;
        uint32_t dt = [rt respondsToSelector:sDt] ? ((uint32_t(*)(id, SEL))objc_msgSend)(rt, sDt) : 0u;
        if (!buf || buf.storageMode != MTLStorageModeShared || dt != 0x10000020u) X1E_NPU_CFAIL("result buf=%p storage=%lu dt=0x%x", (__bridge void *)buf, buf ? (unsigned long)buf.storageMode : 99ul, dt);
        auto sh = [rt respondsToSelector:sShape] ? mps_shape_vec(((id(*)(id, SEL))objc_msgSend)(rt, sShape)) : std::vector<int64_t>{};
        if (sh.empty() || sh.size() > 4u) return false;
        CompiledIoSlot slot{};
        slot.tensor_ptr = (uintptr_t)(__bridge void *)rt;
        size_t elms = 1u;
        for (size_t k = 0; k < sh.size(); ++k) {
            if (sh[k] <= 0) return false;
            slot.dims[k] = (uint32_t)sh[k];
            elms *= (size_t)sh[k];
        }
        slot.elms = elms;
        if (buf.length < elms * 4u) return false;
        result_slot_idx[slot.tensor_ptr] = (uint32_t)cg->outputs.size();
        cg->outputs.push_back(slot);
    }

    // 2. Build producer map & consumer count for fusion
    std::unordered_map<uintptr_t, size_t> prod_idx;
    std::unordered_map<uintptr_t, uint32_t> cons_cnt;
    std::unordered_map<uintptr_t, std::vector<size_t>> cons_list;
    for (size_t i = 0; i < rec.ops.size(); ++i) {
        const auto & op = rec.ops[i];
        prod_idx[op.out_tensor] = i;
        for (uintptr_t in_t : op.in_tensors) {
            if (in_t) {
                cons_cnt[in_t]++;
                cons_list[in_t].push_back(i);
            }
        }
    }

    // Helper: resolve constant tensor (follows Reshape aliases)
    auto resolve_const = [&](uintptr_t t) -> const RecordedConst * {
        for (int depth = 0; depth < 8; ++depth) {
            auto cit = rec.consts.find(t);
            if (cit != rec.consts.end()) return &cit->second;
            auto pit = prod_idx.find(t);
            if (pit == prod_idx.end()) return nullptr;
            const auto & pop = rec.ops[pit->second];
            if (pop.kind == MpsOpKind::Reshape && !pop.in_tensors.empty()) {
                t = pop.in_tensors[0];
                continue;
            }
            return nullptr;
        }
        return nullptr;
    };

    auto const_to_f32_vec = [&](const RecordedConst *rc, std::vector<float> &out) -> bool {
        if (!rc) return false;
        if (rc->is_scalar) {
            out.assign(1u, (float)rc->scalar_val);
            return true;
        }
        if (rc->dataType == 0x10000020u && (rc->bytes.size() % 4u) == 0u) {
            const size_t n = rc->bytes.size() / 4u;
            out.resize(n);
            memcpy(out.data(), rc->bytes.data(), rc->bytes.size());
            return true;
        }
        if (rc->dataType == 0x10000010u && (rc->bytes.size() % 2u) == 0u) {
            const size_t n = rc->bytes.size() / 2u;
            out.resize(n);
            const uint16_t *h = reinterpret_cast<const uint16_t *>(rc->bytes.data());
            for (size_t i = 0; i < n; ++i) out[i] = f16_bits_to_f32(h[i]);
            return true;
        }
        return false;
    };

    // 3. Emit EXEC_GRAPH tensors & ops
    struct TensorMeta {
        uint16_t tid = 0xFFFFu;
        uint32_t dims[4] = {1u, 1u, 1u, 1u}; // NCHW [1,C,H,W] if is_nchw else original shape
        uint32_t raw_dims[4] = {1u, 1u, 1u, 1u};
        uint32_t rank = 4u;
        bool is_nchw = false;
        // Deferred zero pad (bottom/right only): tid still holds the unpadded NCHW tensor, dims[] are the
        // padded shape. Only produced for a Pad whose sole consumer is a DWConv2D; that consumer either
        // folds it (stride-2 3x3 VALID -> DWCONV3 pad=0 with explicit Ho/Wo; kernels zero-fill
        // out-of-range taps) or materializes the PAD op first.
        uint32_t vpad_b = 0u, vpad_r = 0u;
    };
    std::vector<x1e_npu_graph_tensor_t> g_tensors;
    std::vector<x1e_npu_graph_op_t> g_ops;
    std::vector<uint8_t> wt_data;
    std::unordered_map<uintptr_t, TensorMeta> tmap;
    std::unordered_set<size_t> consumed_ops;

    auto add_wt = [&](const void *data, uint32_t bytes, uint16_t dtype, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) -> uint16_t {
        uint32_t off = (uint32_t)wt_data.size();
        uint32_t al = (bytes + 127u) & ~127u;
        wt_data.resize(off + al, 0u);
        if (bytes > 0u && data) memcpy(wt_data.data() + off, data, bytes);
        x1e_npu_graph_tensor_t t{};
        t.loc = X1E_NPU_TLOC_EXT_BUF;
        t.dtype = dtype;
        t.ext_idx = 1u; // wt_buf
        t.byte_offset = off;
        t.byte_size = bytes;
        t.dims[0] = d0; t.dims[1] = d1; t.dims[2] = d2; t.dims[3] = d3;
        uint16_t id = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        return id;
    };

    auto add_interm = [&](uint32_t bytes, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) -> uint16_t {
        x1e_npu_graph_tensor_t t{};
        t.loc = X1E_NPU_TLOC_VTCM_ARENA;
        t.dtype = X1E_NPU_DTYPE_FP16;
        t.ext_idx = 0u;
        t.byte_offset = 0u;
        t.byte_size = bytes;
        t.dims[0] = d0; t.dims[1] = d1; t.dims[2] = d2; t.dims[3] = d3;
        uint16_t id = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        return id;
    };

    auto add_ext_io = [&](uint32_t ext_idx, uint32_t bytes, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) -> uint16_t {
        x1e_npu_graph_tensor_t t{};
        t.loc = X1E_NPU_TLOC_EXT_BUF;
        t.dtype = X1E_NPU_DTYPE_FP16;
        t.ext_idx = ext_idx;
        t.byte_offset = 0u;
        t.byte_size = bytes;
        t.dims[0] = d0; t.dims[1] = d1; t.dims[2] = d2; t.dims[3] = d3;
        uint16_t id = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        return id;
    };

    auto make_const_tensor = [&](uintptr_t ptr, uint32_t expected_elms) -> uint16_t {
        const RecordedConst *rc = resolve_const(ptr);
        std::vector<float> fv;
        if (!const_to_f32_vec(rc, fv)) return 0xFFFFu;
        if (expected_elms > 0u && fv.size() == 1u && expected_elms > 1u) {
            fv.assign(expected_elms, fv[0]);
        }
        std::vector<uint16_t> f16(fv.size());
        for (size_t i = 0; i < fv.size(); ++i) f16[i] = f32_to_f16_bits(fv[i]);
        uint32_t d0 = 1, d1 = 1, d2 = 1, d3 = (uint32_t)f16.size();
        if (rc->shape.size() == 4u) {
            d0 = (uint32_t)rc->shape[0]; d1 = (uint32_t)rc->shape[1];
            d2 = (uint32_t)rc->shape[2]; d3 = (uint32_t)rc->shape[3];
        }
        return add_wt(f16.data(), (uint32_t)(f16.size() * 2u), X1E_NPU_DTYPE_FP16, d0, d1, d2, d3);
    };

    auto check_act_op = [&](size_t idx) -> uint16_t {
        const auto & op = rec.ops[idx];
        if (op.kind == MpsOpKind::ReLU) return X1E_NPU_ACT_RELU;
        if (op.kind == MpsOpKind::Tanh) return X1E_NPU_ACT_TANH;
        if (op.kind == MpsOpKind::Clamp && op.in_tensors.size() >= 3u) {
            const RecordedConst *cmin = resolve_const(op.in_tensors[1]);
            const RecordedConst *cmax = resolve_const(op.in_tensors[2]);
            if (cmin && cmax && cmin->is_scalar && cmax->is_scalar &&
                cmin->scalar_val == 0.0 && cmax->scalar_val == 6.0) {
                return X1E_NPU_ACT_RELU6;
            }
        }
        return X1E_NPU_ACT_NONE;
    };

    auto try_fuse_post_act = [&](uintptr_t cur_t, uint16_t & out_act) -> uintptr_t {
        out_act = X1E_NPU_ACT_NONE;
        if (result_slot_idx.count(cur_t)) return cur_t;
        if (cons_cnt[cur_t] != 1u) return cur_t;
        const auto & cl = cons_list[cur_t];
        if (cl.empty()) return cur_t;
        uint16_t act = check_act_op(cl[0]);
        if (act != X1E_NPU_ACT_NONE) {
            consumed_ops.insert(cl[0]);
            out_act = act;
            return rec.ops[cl[0]].out_tensor;
        }
        return cur_t;
    };

    auto ensure_flat = [&](const TensorMeta & tm) -> TensorMeta {
        if (!tm.is_nchw) return tm;
        const uint32_t N = tm.dims[0], C = tm.dims[1], H = tm.dims[2], W = tm.dims[3];
        uint16_t out_tid = add_interm(N * C * H * W * 2u, N, H, W, C);
        x1e_npu_graph_op_t top{};
        top.opcode = X1E_NPU_GOP_TRANSPOSE;
        top.n_inputs = 1u;
        top.in[0] = tm.tid;
        top.out = out_tid;
        top.p[0] = N; top.p[1] = C; top.p[2] = H; top.p[3] = W;
        top.p[4] = 0u; top.p[5] = 2u; top.p[6] = 3u; top.p[7] = 1u; // NCHW -> NHWC
        g_ops.push_back(top);
        TensorMeta r{};
        r.tid = out_tid;
        r.dims[0] = N; r.dims[1] = H; r.dims[2] = W; r.dims[3] = C;
        r.raw_dims[0] = N; r.raw_dims[1] = H; r.raw_dims[2] = W; r.raw_dims[3] = C;
        r.rank = 4u;
        r.is_nchw = false;
        return r;
    };

    auto ensure_nchw = [&](const TensorMeta & tm) -> TensorMeta {
        if (tm.is_nchw || tm.rank != 4u) return tm;
        const uint32_t N = tm.dims[0], H = tm.dims[1], W = tm.dims[2], C = tm.dims[3];
        if ((H == 1u && W == 1u) || C == 1u) {
            TensorMeta r = tm;
            r.dims[0] = N; r.dims[1] = C; r.dims[2] = H; r.dims[3] = W;
            r.is_nchw = true;
            return r;
        }
        uint16_t out_tid = add_interm(N * C * H * W * 2u, N, C, H, W);
        x1e_npu_graph_op_t top{};
        top.opcode = X1E_NPU_GOP_TRANSPOSE;
        top.n_inputs = 1u;
        top.in[0] = tm.tid;
        top.out = out_tid;
        top.p[0] = N; top.p[1] = H; top.p[2] = W; top.p[3] = C;
        top.p[4] = 0u; top.p[5] = 3u; top.p[6] = 1u; top.p[7] = 2u; // NHWC -> NCHW
        g_ops.push_back(top);
        TensorMeta r = tm;
        r.tid = out_tid;
        r.dims[0] = N; r.dims[1] = C; r.dims[2] = H; r.dims[3] = W;
        r.is_nchw = true;
        return r;
    };

    // Main compilation loop
    for (size_t oi = 0; oi < rec.ops.size(); ++oi) {
        if (consumed_ops.count(oi)) continue;
        const auto & op = rec.ops[oi];
        if (op.kind == MpsOpKind::ConstData || op.kind == MpsOpKind::ConstScalar) continue;

        if (op.kind == MpsOpKind::Placeholder) {
            auto fit = feed_slot_idx.find(op.out_tensor);
            if (fit == feed_slot_idx.end()) return false;
            const auto & slot = cg->inputs[fit->second];
            const uint32_t ext_idx = 3u + fit->second;
            TensorMeta tm{};
            if (slot.is_nchw_conv) {
                const uint32_t N = slot.dims[0], H = slot.dims[1], W = slot.dims[2], C = slot.dims[3];
                tm.tid = add_ext_io(ext_idx, (uint32_t)(slot.elms * 2u), N, C, H, W);
                tm.dims[0] = N; tm.dims[1] = C; tm.dims[2] = H; tm.dims[3] = W;
                tm.raw_dims[0] = N; tm.raw_dims[1] = H; tm.raw_dims[2] = W; tm.raw_dims[3] = C;
                tm.rank = 4u;
                tm.is_nchw = true;
            } else {
                tm.tid = add_ext_io(ext_idx, (uint32_t)(slot.elms * 2u), slot.dims[0], slot.dims[1], slot.dims[2], slot.dims[3]);
                for (int k = 0; k < 4; ++k) { tm.dims[k] = slot.dims[k]; tm.raw_dims[k] = slot.dims[k]; }
                tm.rank = (uint32_t)op.out_shape.size();
                tm.is_nchw = false;
            }
            tmap[op.out_tensor] = tm;
            continue;
        }

        if (op.kind == MpsOpKind::Conv2D || op.kind == MpsOpKind::DWConv2D) {
            if (op.in_tensors.size() < 2u || op.dx < 1u || op.dy < 1u || op.dx > 8u || op.dy > 8u ||
                op.dataLayout != 1u || op.weightsLayout != 3u) {
                X1E_NPU_CFAIL("conv bad params idx=%zu dx=%u dy=%u dl=%u wl=%u", oi, op.dx, op.dy, op.dataLayout, op.weightsLayout);
            }
            auto it_in = tmap.find(op.in_tensors[0]);
            if (it_in == tmap.end() || it_in->second.rank != 4u) {
                X1E_NPU_CFAIL("conv bad input idx=%zu rank=%u", oi, (it_in != tmap.end()) ? it_in->second.rank : 0u);
            }
            TensorMeta tin = ensure_nchw(it_in->second);
            const uint32_t Nb = tin.dims[0], Ci = tin.dims[1], Hi = tin.dims[2], Wi = tin.dims[3];
            if (op.out_shape.size() != 4u || op.out_shape[0] != 1) X1E_NPU_CFAIL("conv bad out_shape idx=%zu", oi);
            // Deferred bottom/right zero pad from a preceding Pad op (see TensorMeta::vpad_*)
            const bool vpad = (tin.vpad_b | tin.vpad_r) != 0u;
            const uint32_t Ho = (uint32_t)op.out_shape[1], Wo = (uint32_t)op.out_shape[2], Co = (uint32_t)op.out_shape[3];

            const RecordedConst *wrc = resolve_const(op.in_tensors[1]);
            std::vector<float> w_raw;
            if (!const_to_f32_vec(wrc, w_raw)) X1E_NPU_CFAIL("conv non-const weight idx=%zu", oi);

            uint32_t KH_raw = 0, KW_raw = 0, ci_g = 0;
            if (op.kind == MpsOpKind::Conv2D) {
                if (wrc->shape.size() != 4u || wrc->shape[3] != (int64_t)Co) X1E_NPU_CFAIL("conv2d wt shape mismatch idx=%zu", oi);
                KH_raw = (uint32_t)wrc->shape[0]; KW_raw = (uint32_t)wrc->shape[1]; ci_g = (uint32_t)wrc->shape[2];
                if (op.groups == 0u || Ci != ci_g * op.groups) X1E_NPU_CFAIL("conv2d groups mismatch idx=%zu Ci=%u ci_g=%u g=%u", oi, Ci, ci_g, op.groups);
            } else {
                // DWConv2D: shape may be [KH,KW,C,1] or reshaped [1,KH,KW,C]
                if (wrc->shape.size() == 4u && wrc->shape[3] == 1) {
                    KH_raw = (uint32_t)wrc->shape[0]; KW_raw = (uint32_t)wrc->shape[1]; ci_g = (uint32_t)wrc->shape[2];
                } else if (wrc->shape.size() == 4u && wrc->shape[0] == 1) {
                    KH_raw = (uint32_t)wrc->shape[1]; KW_raw = (uint32_t)wrc->shape[2]; ci_g = (uint32_t)wrc->shape[3];
                } else {
                    X1E_NPU_CFAIL("dwconv wt shape unsupported idx=%zu sz=%zu", oi, wrc->shape.size());
                }
                if (ci_g != Ci || Co != Ci) X1E_NPU_CFAIL("dwconv ch mismatch idx=%zu Ci=%u ci_g=%u Co=%u", oi, Ci, ci_g, Co);
            }

            // Dilated kernel zero-fill expansion (effective kernel size before padding calculation)
            const uint32_t KH = (op.dy > 1u) ? ((KH_raw - 1u) * op.dy + 1u) : KH_raw;
            const uint32_t KW = (op.dx > 1u) ? ((KW_raw - 1u) * op.dx + 1u) : KW_raw;

            // Compute padding
            uint32_t pL = op.pL, pR = op.pR, pT = op.pT, pB = op.pB;
            if (op.padStyle == 1u) { // TF_VALID
                pL = pR = pT = pB = 0u;
            } else if (op.padStyle == 2u) { // TF_SAME
                const int32_t need_h = std::max<int32_t>(0, (int32_t)(Ho - 1u) * (int32_t)op.sy + (int32_t)KH - (int32_t)Hi);
                const int32_t need_w = std::max<int32_t>(0, (int32_t)(Wo - 1u) * (int32_t)op.sx + (int32_t)KW - (int32_t)Wi);
                pT = (uint32_t)(need_h / 2); pB = (uint32_t)need_h - pT;
                pL = (uint32_t)(need_w / 2); pR = (uint32_t)need_w - pL;
            }

            uint16_t src_tid = tin.tid;
            uint32_t cur_Hi = Hi, cur_Wi = Wi;
            uint32_t ph = pT, pw = pL;
            bool vpad_folded = false;
            if (vpad) {
                const uint32_t uHi = Hi - tin.vpad_b, uWi = Wi - tin.vpad_r;
                const uint32_t Ho_c = (uint32_t)op.out_shape[1], Wo_c = (uint32_t)op.out_shape[2];
                if (op.kind == MpsOpKind::DWConv2D && KH == 3u && KW == 3u && op.sx == 2u && op.sy == 2u &&
                    pT == 0u && pB == 0u && pL == 0u && pR == 0u && op.dx == 1u && op.dy == 1u &&
                    (Ho_c - 1u) * 2u + 3u <= Hi && (Wo_c - 1u) * 2u + 3u <= Wi && 2u * Wo_c <= uWi + 1u) {
                    cur_Hi = uHi; cur_Wi = uWi;   // taps past uHi/uWi read as zero == the elided pad
                    vpad_folded = true;
                } else {
                    // Materialize the deferred pad exactly as the Pad lowering would have
                    uint16_t ptid = add_interm(Nb * Ci * Hi * Wi * 2u, Nb, Ci, Hi, Wi);
                    x1e_npu_graph_op_t pop{};
                    pop.opcode = X1E_NPU_GOP_PAD;
                    pop.n_inputs = 1u;
                    pop.in[0] = src_tid; pop.out = ptid;
                    pop.p[0] = X1E_NPU_PAD_CONST; pop.p[1] = 0u;
                    pop.p[2] = Nb; pop.p[3] = Ci; pop.p[4] = uHi; pop.p[5] = uWi;
                    pop.p[6] = 0u; pop.p[7] = 0u; pop.p[8] = 0u; pop.p[9] = 0u;
                    g_ops.push_back(pop);
                    src_tid = ptid;
                }
            }
            if (pT != pB || pL != pR) {
                const uint32_t pHi = Hi + pT + pB, pWi = Wi + pL + pR;
                uint16_t ptid = add_interm(Nb * Ci * pHi * pWi * 2u, Nb, Ci, pHi, pWi);
                x1e_npu_graph_op_t pop{};
                pop.opcode = X1E_NPU_GOP_PAD;
                pop.n_inputs = 1u;
                pop.in[0] = src_tid;
                pop.out = ptid;
                pop.p[0] = X1E_NPU_PAD_CONST;
                pop.p[1] = 0u; // 0.0f
                pop.p[2] = Nb; pop.p[3] = Ci; pop.p[4] = Hi; pop.p[5] = Wi;
                pop.p[6] = 0u; pop.p[7] = 0u; pop.p[8] = pT; pop.p[9] = pL;
                g_ops.push_back(pop);
                src_tid = ptid;
                cur_Hi = pHi; cur_Wi = pWi;
                ph = 0u; pw = 0u;
            }

            // Fuse single-consumer Bias Add
            uintptr_t cur_t = op.out_tensor;
            uint16_t bias_tid = 0xFFFFu;
            if (!result_slot_idx.count(cur_t) && cons_cnt[cur_t] == 1u) {
                size_t bi = cons_list[cur_t][0];
                const auto & bop = rec.ops[bi];
                if (bop.kind == MpsOpKind::Add && bop.in_tensors.size() == 2u) {
                    uintptr_t other = (bop.in_tensors[0] == cur_t) ? bop.in_tensors[1] : bop.in_tensors[0];
                    const RecordedConst *brc = resolve_const(other);
                    std::vector<float> bv;
                    if (brc && const_to_f32_vec(brc, bv) && bv.size() == Co) {
                        std::vector<uint16_t> bf16(Co);
                        for (uint32_t c = 0; c < Co; ++c) bf16[c] = f32_to_f16_bits(bv[c]);
                        bias_tid = add_wt(bf16.data(), Co * 2u, X1E_NPU_DTYPE_FP16, 1u, 1u, 1u, Co);
                        consumed_ops.insert(bi);
                        cur_t = bop.out_tensor;
                    }
                }
            }
            // Fuse single-consumer ReLU / ReLU6 / Tanh
            uint16_t act = X1E_NPU_ACT_NONE;
            cur_t = try_fuse_post_act(cur_t, act);

            uint16_t out_tid = add_interm(Nb * Co * Ho * Wo * 2u, Nb, Co, Ho, Wo);
            if (op.kind == MpsOpKind::DWConv2D) {
                // Convert HWIO [KH_raw,KW_raw,C,1] -> OIHW [C,KH,KW] (with zero-filled dilation if dx/dy > 1)
                std::vector<uint16_t> dw16((size_t)Ci * KH * KW, 0u);
                for (uint32_t kh = 0u; kh < KH_raw; ++kh) {
                    for (uint32_t kw = 0u; kw < KW_raw; ++kw) {
                        const uint32_t ekh = kh * op.dy, ekw = kw * op.dx;
                        for (uint32_t c = 0u; c < Ci; ++c) {
                            dw16[((size_t)c * KH + ekh) * KW + ekw] = f32_to_f16_bits(w_raw[(kh * KW_raw + kw) * Ci + c]);
                        }
                    }
                }
                uint16_t w_tid = add_wt(dw16.data(), (uint32_t)(dw16.size() * 2u), X1E_NPU_DTYPE_FP16, Ci, 1u, KH, KW);
                x1e_npu_graph_op_t gop{};
                if (vpad_folded || (KH == 3u && KW == 3u && op.sx == op.sy && ph == pw)) {
                    gop.opcode = X1E_NPU_GOP_DWCONV3_F16;
                    gop.act = act;
                    gop.n_inputs = (bias_tid != 0xFFFFu) ? 3u : 2u;
                    gop.in[0] = src_tid; gop.in[1] = w_tid; gop.in[2] = bias_tid;
                    gop.out = out_tid;
                    gop.p[0] = Ci; gop.p[1] = cur_Hi; gop.p[2] = cur_Wi;
                    gop.p[3] = op.sx; gop.p[4] = ph;
                    gop.p[5] = Ho; gop.p[6] = Wo; gop.p[7] = Nb;
                } else {
                    gop.opcode = X1E_NPU_GOP_CONV2D_F16;
                    gop.flags = 0u;
                    gop.act = act;
                    gop.n_inputs = (bias_tid != 0xFFFFu) ? 3u : 2u;
                    gop.in[0] = src_tid; gop.in[1] = w_tid; gop.in[2] = bias_tid;
                    gop.out = out_tid;
                    gop.p[0] = Nb; gop.p[1] = Ci; gop.p[2] = cur_Hi; gop.p[3] = cur_Wi;
                    gop.p[4] = Co; gop.p[5] = KH; gop.p[6] = KW;
                    gop.p[7] = op.sy; gop.p[8] = op.sx; gop.p[9] = ph; gop.p[10] = pw; gop.p[11] = Ci;
                }
                g_ops.push_back(gop);
            } else {
                // Convert HWIO [KH_raw,KW_raw,ci_g,Co] -> OIHW [Co,ci_g,KH,KW] (with zero-filled dilation)
                std::vector<float> w_oihw((size_t)Co * ci_g * KH * KW, 0.0f);
                for (uint32_t co = 0u; co < Co; ++co) {
                    for (uint32_t ic = 0u; ic < ci_g; ++ic) {
                        for (uint32_t kh = 0u; kh < KH_raw; ++kh) {
                            for (uint32_t kw = 0u; kw < KW_raw; ++kw) {
                                const uint32_t ekh = kh * op.dy, ekw = kw * op.dx;
                                w_oihw[(((size_t)co * ci_g + ic) * KH + ekh) * KW + ekw] =
                                    w_raw[(((size_t)kh * KW_raw + kw) * ci_g + ic) * Co + co];
                            }
                        }
                    }
                }
                uint16_t cflags = 0u;
                uint16_t w_tid = 0xFFFFu;
                std::vector<uint16_t> packed;
                if (try_a_prepack_ig3_conv(Nb, Ci, cur_Hi, cur_Wi, Co, KH, KW, op.sx, op.sy, ph, pw, Ho, Wo, op.groups, w_oihw, packed)) {
                    cflags |= (uint16_t)(X1E_NPU_CONV_FLAG_A_PREPACKED | X1E_NPU_CONV_FLAG_IG3);
                    w_tid = add_wt(packed.data(), (uint32_t)(packed.size() * 2u), X1E_NPU_DTYPE_FP16, Co, ci_g, KH, KW);
                } else if (try_a_prepack_nchw_conv(Nb, Ci, cur_Hi, cur_Wi, Co, KH, KW, op.sx, op.sy, ph, pw, Ho, Wo, op.groups, w_oihw, packed)) {
                    cflags |= (uint16_t)X1E_NPU_CONV_FLAG_A_PREPACKED;
                    w_tid = add_wt(packed.data(), (uint32_t)(packed.size() * 2u), X1E_NPU_DTYPE_FP16, Co, ci_g, KH, KW);
                } else {
                    std::vector<uint16_t> w16(w_oihw.size());
                    for (size_t i = 0; i < w_oihw.size(); ++i) w16[i] = f32_to_f16_bits(w_oihw[i]);
                    w_tid = add_wt(w16.data(), (uint32_t)(w16.size() * 2u), X1E_NPU_DTYPE_FP16, Co, ci_g, KH, KW);
                }
                x1e_npu_graph_op_t gop{};
                gop.opcode = X1E_NPU_GOP_CONV2D_F16;
                gop.flags = cflags;
                gop.act = act;
                gop.n_inputs = (bias_tid != 0xFFFFu) ? 3u : 2u;
                gop.in[0] = src_tid; gop.in[1] = w_tid; gop.in[2] = bias_tid;
                gop.out = out_tid;
                gop.p[0] = Nb; gop.p[1] = Ci; gop.p[2] = cur_Hi; gop.p[3] = cur_Wi;
                gop.p[4] = Co; gop.p[5] = KH; gop.p[6] = KW;
                gop.p[7] = op.sx; gop.p[8] = op.sy; gop.p[9] = ph; gop.p[10] = pw; gop.p[11] = op.groups;
                g_ops.push_back(gop);
            }

            TensorMeta tm{};
            tm.tid = out_tid;
            tm.dims[0] = Nb; tm.dims[1] = Co; tm.dims[2] = Ho; tm.dims[3] = Wo;
            tm.raw_dims[0] = Nb; tm.raw_dims[1] = Ho; tm.raw_dims[2] = Wo; tm.raw_dims[3] = Co;
            tm.rank = 4u;
            tm.is_nchw = true;
            tmap[cur_t] = tm;
            continue;
        }

        if (op.kind == MpsOpKind::Add || op.kind == MpsOpKind::Sub ||
            op.kind == MpsOpKind::Mul || op.kind == MpsOpKind::Div || op.kind == MpsOpKind::Min) {
            if (op.in_tensors.size() != 2u) X1E_NPU_CFAIL("bin2 bad inputs idx=%zu", oi);
            auto ita = tmap.find(op.in_tensors[0]);
            auto itb = tmap.find(op.in_tensors[1]);
            bool a_is_t = (ita != tmap.end());
            bool b_is_t = (itb != tmap.end());
            if (!a_is_t && !b_is_t) X1E_NPU_CFAIL("bin2 neither input in tmap idx=%zu kind=%d", oi, (int)op.kind);

            uint32_t bop = X1E_NPU_BIN_ADD;
            if (op.kind == MpsOpKind::Sub) bop = X1E_NPU_BIN_SUB;
            else if (op.kind == MpsOpKind::Mul) bop = X1E_NPU_BIN_MUL;
            else if (op.kind == MpsOpKind::Div) bop = X1E_NPU_BIN_DIV;
            else if (op.kind == MpsOpKind::Min) bop = X1E_NPU_BIN_MIN;

            uintptr_t cur_t = op.out_tensor;
            uint16_t act = X1E_NPU_ACT_NONE;
            cur_t = try_fuse_post_act(cur_t, act);

            TensorMeta out_tm{};
            uint16_t tid_a = 0xFFFFu, tid_b = 0xFFFFu;
            uint32_t bmode = 0u, p2 = 0u, p3 = 0u;
            if (a_is_t && b_is_t) {
                TensorMeta ta = ita->second, tb = itb->second;
                if (ta.is_nchw != tb.is_nchw) { ta = ensure_flat(ta); tb = ensure_flat(tb); }
                tid_a = ta.tid; tid_b = tb.tid;
                out_tm = ta;
                uint32_t ea = ta.dims[0] * ta.dims[1] * ta.dims[2] * ta.dims[3];
                uint32_t eb = tb.dims[0] * tb.dims[1] * tb.dims[2] * tb.dims[3];
                if (ea == eb) {
                    bmode = 0u;
                } else if (ta.is_nchw && eb == ta.dims[1] && tb.dims[2] == 1u && tb.dims[3] == 1u) {
                    bmode = 2u; p2 = ta.dims[1]; p3 = ta.dims[2] * ta.dims[3];
                } else {
                    bmode = 4u;
                }
            } else if (a_is_t) {
                const TensorMeta & ta = ita->second;
                tid_a = ta.tid;
                const RecordedConst *rc = resolve_const(op.in_tensors[1]);
                std::vector<float> fv;
                if (!const_to_f32_vec(rc, fv)) X1E_NPU_CFAIL("bin2 non-const rhs idx=%zu", oi);
                out_tm = ta;
                if (fv.size() == 1u) {
                    tid_b = make_const_tensor(op.in_tensors[1], 1u);
                    bmode = 1u;
                } else if (ta.is_nchw && fv.size() == ta.dims[1]) {
                    tid_b = make_const_tensor(op.in_tensors[1], 0u);
                    bmode = 2u; p2 = ta.dims[1]; p3 = ta.dims[2] * ta.dims[3];
                } else if (!ta.is_nchw && fv.size() == ta.dims[3]) {
                    tid_b = make_const_tensor(op.in_tensors[1], 0u);
                    bmode = 3u; p2 = ta.dims[3];
                } else {
                    tid_b = make_const_tensor(op.in_tensors[1], 0u);
                    bmode = 4u;
                }
            } else {
                // left is const, right is tensor (e.g. 1.0 - x)
                const TensorMeta & tb = itb->second;
                tid_a = make_const_tensor(op.in_tensors[0], 0u);
                if (tid_a == 0xFFFFu) X1E_NPU_CFAIL("bin2 bad lhs const idx=%zu", oi);
                tid_b = tb.tid;
                out_tm = tb;
                bmode = 4u;
            }
            if (tid_a == 0xFFFFu || tid_b == 0xFFFFu) X1E_NPU_CFAIL("bin2 invalid tid idx=%zu", oi);
            const uint32_t out_elms = out_tm.dims[0] * out_tm.dims[1] * out_tm.dims[2] * out_tm.dims[3];
            out_tm.tid = add_interm(out_elms * 2u, out_tm.dims[0], out_tm.dims[1], out_tm.dims[2], out_tm.dims[3]);

            x1e_npu_graph_op_t gop{};
            gop.opcode = X1E_NPU_GOP_BINARY_EW;
            gop.act = act;
            gop.n_inputs = 2u;
            gop.in[0] = tid_a; gop.in[1] = tid_b;
            gop.out = out_tm.tid;
            gop.p[0] = bop; gop.p[1] = bmode; gop.p[2] = p2; gop.p[3] = p3;
            g_ops.push_back(gop);
            tmap[cur_t] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::ReLU || op.kind == MpsOpKind::Tanh || op.kind == MpsOpKind::Clamp) {
            if (op.in_tensors.empty()) X1E_NPU_CFAIL("unary empty inputs idx=%zu", oi);
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end()) X1E_NPU_CFAIL("unary missing input idx=%zu", oi);
            uint16_t uact = check_act_op(oi);
            if (uact == X1E_NPU_ACT_NONE) X1E_NPU_CFAIL("unary unsupported act idx=%zu kind=%d", oi, (int)op.kind);
            TensorMeta out_tm = it->second;
            const uint32_t elms = out_tm.dims[0] * out_tm.dims[1] * out_tm.dims[2] * out_tm.dims[3];
            out_tm.tid = add_interm(elms * 2u, out_tm.dims[0], out_tm.dims[1], out_tm.dims[2], out_tm.dims[3]);
            x1e_npu_graph_op_t gop{};
            gop.opcode = X1E_NPU_GOP_UNARY_ACT;
            gop.act = uact;
            gop.n_inputs = 1u;
            gop.in[0] = it->second.tid;
            gop.out = out_tm.tid;
            gop.p[0] = uact;
            g_ops.push_back(gop);
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::Pad) {
            if (op.in_tensors.empty()) X1E_NPU_CFAIL("pad empty inputs idx=%zu", oi);
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end() || it->second.rank != 4u) X1E_NPU_CFAIL("pad bad input idx=%zu", oi);
            TensorMeta tin = ensure_nchw(it->second);
            if (op.leftPad[0] != 0 || op.leftPad[3] != 0 || op.rightPad[0] != 0 || op.rightPad[3] != 0) X1E_NPU_CFAIL("pad non-spatial idx=%zu", oi);
            const uint32_t pT = (uint32_t)op.leftPad[1], pB = (uint32_t)op.rightPad[1];
            const uint32_t pL = (uint32_t)op.leftPad[2], pR = (uint32_t)op.rightPad[2];
            const uint32_t Nb = tin.dims[0], C = tin.dims[1], Hi = tin.dims[2], Wi = tin.dims[3];
            const uint32_t Ho = Hi + pT + pB, Wo = Wi + pL + pR;
            const bool zero_const = (op.padMode != 1 && op.padMode != 3 && op.padConstVal == 0.0);
            if (padfold_enabled() && zero_const && pT == 0u && pL == 0u && pB <= 1u && pR <= 1u && (pB | pR) &&
                tin.vpad_b == 0u && tin.vpad_r == 0u &&
                !result_slot_idx.count(op.out_tensor) && cons_cnt[op.out_tensor] == 1u &&
                rec.ops[cons_list[op.out_tensor][0]].kind == MpsOpKind::DWConv2D) {
                TensorMeta out_tm = tin;  // keep unpadded tid; defer to the DWConv consumer
                out_tm.dims[2] = Ho; out_tm.dims[3] = Wo;
                out_tm.raw_dims[1] = Ho; out_tm.raw_dims[2] = Wo;
                out_tm.vpad_b = pB; out_tm.vpad_r = pR;
                tmap[op.out_tensor] = out_tm;
                continue;
            }
            uint16_t out_tid = add_interm(Nb * C * Ho * Wo * 2u, Nb, C, Ho, Wo);
            float cval = (float)op.padConstVal;
            uint32_t cbits = 0u; memcpy(&cbits, &cval, 4u);
            x1e_npu_graph_op_t gop{};
            gop.opcode = X1E_NPU_GOP_PAD;
            gop.n_inputs = 1u;
            gop.in[0] = tin.tid; gop.out = out_tid;
            gop.p[0] = (op.padMode == 1) ? X1E_NPU_PAD_REFLECT : ((op.padMode == 3) ? X1E_NPU_PAD_REPLICATE : X1E_NPU_PAD_CONST);
            gop.p[1] = cbits;
            gop.p[2] = Nb; gop.p[3] = C; gop.p[4] = Hi; gop.p[5] = Wi;
            gop.p[6] = 0u; gop.p[7] = 0u; gop.p[8] = pT; gop.p[9] = pL;
            g_ops.push_back(gop);
            TensorMeta out_tm = tin;
            out_tm.tid = out_tid; out_tm.dims[2] = Ho; out_tm.dims[3] = Wo;
            out_tm.raw_dims[1] = Ho; out_tm.raw_dims[2] = Wo;
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::Concat) {
            if (op.in_tensors.empty() || op.out_shape.size() > 4u) X1E_NPU_CFAIL("concat bad params idx=%zu", oi);
            std::vector<TensorMeta> ins;
            bool all_nchw = true;
            for (uintptr_t it_p : op.in_tensors) {
                auto it = tmap.find(it_p);
                if (it == tmap.end()) X1E_NPU_CFAIL("concat missing input idx=%zu", oi);
                if (!it->second.is_nchw) all_nchw = false;
                ins.push_back(it->second);
            }
            const int64_t rnk = (int64_t)op.out_shape.size();
            const int64_t norm_ax = (op.axis < 0) ? (rnk + op.axis) : op.axis;
            uint32_t outer = 1u, inner = 1u, nchw_ax = (uint32_t)norm_ax;
            TensorMeta out_tm{};
            out_tm.rank = (uint32_t)rnk;
            for (int i = 0; i < 4; ++i) out_tm.raw_dims[i] = (i < rnk) ? (uint32_t)op.out_shape[i] : 1u;
            if (all_nchw && rnk == 4 && norm_ax == 3) {
                out_tm.is_nchw = true;
                out_tm.dims[0] = (uint32_t)op.out_shape[0];
                out_tm.dims[1] = (uint32_t)op.out_shape[3];
                out_tm.dims[2] = (uint32_t)op.out_shape[1];
                out_tm.dims[3] = (uint32_t)op.out_shape[2];
                outer = out_tm.dims[0];
                inner = out_tm.dims[2] * out_tm.dims[3];
                nchw_ax = 1u;
            } else {
                for (auto & tm : ins) tm = ensure_flat(tm);
                out_tm.is_nchw = false;
                for (int i = 0; i < 4; ++i) out_tm.dims[i] = out_tm.raw_dims[i];
                for (int64_t i = 0; i < norm_ax; ++i) outer *= (uint32_t)op.out_shape[i];
                for (int64_t i = norm_ax + 1; i < rnk; ++i) inner *= (uint32_t)op.out_shape[i];
            }
            // Chain <= 4-way concats if needed
            uint16_t cur_tid = ins[0].tid;
            uint32_t cur_c = (ins[0].dims[0] * ins[0].dims[1] * ins[0].dims[2] * ins[0].dims[3]) / (outer * inner);
            size_t pos = 1u;
            if (ins.size() <= 4u) {
                uint32_t tot_elms = out_tm.dims[0] * out_tm.dims[1] * out_tm.dims[2] * out_tm.dims[3];
                out_tm.tid = add_interm(tot_elms * 2u, out_tm.dims[0], out_tm.dims[1], out_tm.dims[2], out_tm.dims[3]);
                x1e_npu_graph_op_t gop{};
                gop.opcode = X1E_NPU_GOP_CONCAT;
                gop.n_inputs = (uint16_t)ins.size();
                for (size_t k = 0; k < ins.size(); ++k) gop.in[k] = ins[k].tid;
                gop.out = out_tm.tid;
                gop.p[0] = nchw_ax; gop.p[1] = outer; gop.p[2] = inner;
                g_ops.push_back(gop);
            } else {
                // First batch of 4
                uint32_t c_acc = cur_c;
                for (size_t k = 1u; k < 4u; ++k) c_acc += (ins[k].dims[0] * ins[k].dims[1] * ins[k].dims[2] * ins[k].dims[3]) / (outer * inner);
                uint16_t tmp_tid = add_interm(outer * c_acc * inner * 2u, outer, c_acc, 1u, inner);
                x1e_npu_graph_op_t gop{};
                gop.opcode = X1E_NPU_GOP_CONCAT; gop.n_inputs = 4u;
                for (size_t k = 0; k < 4u; ++k) gop.in[k] = ins[k].tid;
                gop.out = tmp_tid; gop.p[0] = nchw_ax; gop.p[1] = outer; gop.p[2] = inner;
                g_ops.push_back(gop);
                pos = 4u;
                cur_tid = tmp_tid;
                while (pos < ins.size()) {
                    size_t take = std::min<size_t>(3u, ins.size() - pos);
                    bool last = (pos + take == ins.size());
                    for (size_t k = 0; k < take; ++k) c_acc += (ins[pos + k].dims[0] * ins[pos + k].dims[1] * ins[pos + k].dims[2] * ins[pos + k].dims[3]) / (outer * inner);
                    uint16_t nxt_tid = last ? add_interm(out_tm.dims[0] * out_tm.dims[1] * out_tm.dims[2] * out_tm.dims[3] * 2u,
                                                         out_tm.dims[0], out_tm.dims[1], out_tm.dims[2], out_tm.dims[3])
                                            : add_interm(outer * c_acc * inner * 2u, outer, c_acc, 1u, inner);
                    x1e_npu_graph_op_t gop2{};
                    gop2.opcode = X1E_NPU_GOP_CONCAT; gop2.n_inputs = (uint16_t)(1u + take);
                    gop2.in[0] = cur_tid;
                    for (size_t k = 0; k < take; ++k) gop2.in[1u + k] = ins[pos + k].tid;
                    gop2.out = nxt_tid; gop2.p[0] = nchw_ax; gop2.p[1] = outer; gop2.p[2] = inner;
                    g_ops.push_back(gop2);
                    cur_tid = nxt_tid;
                    pos += take;
                }
                out_tm.tid = cur_tid;
            }
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::DepthToSpace2D) {
            if (op.in_tensors.empty() || op.blockSize < 2u) X1E_NPU_CFAIL("d2s bad params idx=%zu", oi);
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end() || it->second.rank != 4u) X1E_NPU_CFAIL("d2s bad input idx=%zu", oi);
            TensorMeta tin = ensure_nchw(it->second);
            const uint32_t B = op.blockSize;
            const uint32_t N = tin.dims[0], Ci = tin.dims[1], H = tin.dims[2], W = tin.dims[3];
            if (N != 1u || (Ci % (B * B)) != 0u) return false;
            const uint32_t Co = Ci / (B * B);

            uint16_t cur_tid = tin.tid;
            if (!op.usePixelShuffle) {
                // DCR: [B, B, Co, H*W] -> [Co, B, B, H*W]
                uint16_t dcr_tid = add_interm(Ci * H * W * 2u, Co, B, B, H * W);
                x1e_npu_graph_op_t t0{};
                t0.opcode = X1E_NPU_GOP_TRANSPOSE; t0.n_inputs = 1u; t0.in[0] = cur_tid; t0.out = dcr_tid;
                t0.p[0] = B; t0.p[1] = B; t0.p[2] = Co; t0.p[3] = H * W;
                t0.p[4] = 2u; t0.p[5] = 0u; t0.p[6] = 1u; t0.p[7] = 3u;
                g_ops.push_back(t0);
                cur_tid = dcr_tid;
            }
            // CRD: [Co*B, B, H, W] -> [Co*B, H, W, B]
            uint16_t t1_tid = add_interm(Ci * H * W * 2u, Co * B, H, W, B);
            x1e_npu_graph_op_t t1{};
            t1.opcode = X1E_NPU_GOP_TRANSPOSE; t1.n_inputs = 1u; t1.in[0] = cur_tid; t1.out = t1_tid;
            t1.p[0] = Co * B; t1.p[1] = B; t1.p[2] = H; t1.p[3] = W;
            t1.p[4] = 0u; t1.p[5] = 2u; t1.p[6] = 3u; t1.p[7] = 1u;
            g_ops.push_back(t1);

            // [Co, B, H, W*B] -> [Co, H, B, W*B] == [1, Co, H*B, W*B]
            uint16_t out_tid = add_interm(Ci * H * W * 2u, 1u, Co, H * B, W * B);
            x1e_npu_graph_op_t t2{};
            t2.opcode = X1E_NPU_GOP_TRANSPOSE; t2.n_inputs = 1u; t2.in[0] = t1_tid; t2.out = out_tid;
            t2.p[0] = Co; t2.p[1] = B; t2.p[2] = H; t2.p[3] = W * B;
            t2.p[4] = 0u; t2.p[5] = 2u; t2.p[6] = 1u; t2.p[7] = 3u;
            g_ops.push_back(t2);

            TensorMeta out_tm{};
            out_tm.tid = out_tid;
            out_tm.dims[0] = 1u; out_tm.dims[1] = Co; out_tm.dims[2] = H * B; out_tm.dims[3] = W * B;
            out_tm.raw_dims[0] = 1u; out_tm.raw_dims[1] = H * B; out_tm.raw_dims[2] = W * B; out_tm.raw_dims[3] = Co;
            out_tm.rank = 4u; out_tm.is_nchw = true;
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::Reshape) {
            if (op.in_tensors.empty() || op.out_shape.size() > 4u) X1E_NPU_CFAIL("reshape bad shape idx=%zu", oi);
            if (resolve_const(op.in_tensors[0]) != nullptr) {
                continue; // Constant reshape alias; resolved on-demand via resolve_const()
            }
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end()) X1E_NPU_CFAIL("reshape missing input idx=%zu", oi);
            TensorMeta tm = ensure_flat(it->second);
            tm.rank = (uint32_t)op.out_shape.size();
            for (int i = 0; i < 4; ++i) {
                uint32_t d = (i < (int)op.out_shape.size()) ? (uint32_t)op.out_shape[i] : 1u;
                tm.dims[i] = d;
                tm.raw_dims[i] = d;
            }
            tm.is_nchw = false;
            tmap[op.out_tensor] = tm;
            continue;
        }

        if (op.kind == MpsOpKind::AvgPool2D || op.kind == MpsOpKind::MaxPool2D) {
            if (op.in_tensors.empty() || op.dataLayout != 1u || op.out_shape.size() != 4u) X1E_NPU_CFAIL("pool bad params idx=%zu dl=%u", oi, op.dataLayout);
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end() || it->second.rank != 4u) X1E_NPU_CFAIL("pool bad input idx=%zu", oi);
            TensorMeta tin = ensure_nchw(it->second);
            const uint32_t Nb = tin.dims[0], C = tin.dims[1], Hi = tin.dims[2], Wi = tin.dims[3];
            const uint32_t Ho = (uint32_t)op.out_shape[1], Wo = (uint32_t)op.out_shape[2];
            uint32_t ptype = (op.kind == MpsOpKind::MaxPool2D) ? X1E_NPU_POOL_MAX : X1E_NPU_POOL_AVG;
            if (ptype == X1E_NPU_POOL_AVG && op.kH == Hi && op.kW == Wi && Ho == 1u && Wo == 1u) {
                ptype = X1E_NPU_POOL_GLOBAL_AVG;
            }
            uint32_t ph = op.pT, pw = op.pL;
            if (op.padStyle == 1u) { ph = pw = 0u; }
            else if (op.padStyle == 2u) {
                ph = (uint32_t)(std::max<int32_t>(0, (int32_t)(Ho - 1u) * (int32_t)op.sy + (int32_t)op.kH - (int32_t)Hi) / 2);
                pw = (uint32_t)(std::max<int32_t>(0, (int32_t)(Wo - 1u) * (int32_t)op.sx + (int32_t)op.kW - (int32_t)Wi) / 2);
            }
            uint16_t out_tid = add_interm(Nb * C * Ho * Wo * 2u, Nb, C, Ho, Wo);
            x1e_npu_graph_op_t gop{};
            gop.opcode = X1E_NPU_GOP_POOL;
            gop.n_inputs = 1u; gop.in[0] = tin.tid; gop.out = out_tid;
            gop.p[0] = ptype; gop.p[1] = Nb; gop.p[2] = C; gop.p[3] = Hi; gop.p[4] = Wi;
            gop.p[5] = op.kH; gop.p[6] = op.kW; gop.p[7] = op.sy; gop.p[8] = op.sx; gop.p[9] = ph; gop.p[10] = pw;
            g_ops.push_back(gop);
            TensorMeta out_tm = tin;
            out_tm.tid = out_tid; out_tm.dims[2] = Ho; out_tm.dims[3] = Wo;
            out_tm.raw_dims[1] = Ho; out_tm.raw_dims[2] = Wo;
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::Resize) {
            if (op.in_tensors.empty() || op.dataLayout != 1u || op.out_shape.size() != 4u) X1E_NPU_CFAIL("resize bad params idx=%zu dl=%u", oi, op.dataLayout);
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end() || it->second.rank != 4u) X1E_NPU_CFAIL("resize bad input idx=%zu", oi);
            TensorMeta tin = ensure_nchw(it->second);
            const uint32_t Nb = tin.dims[0], C = tin.dims[1], Hi = tin.dims[2], Wi = tin.dims[3];
            const uint32_t Ho = (uint32_t)op.out_shape[1], Wo = (uint32_t)op.out_shape[2];
            uint16_t out_tid = add_interm(Nb * C * Ho * Wo * 2u, Nb, C, Ho, Wo);
            x1e_npu_graph_op_t gop{};
            gop.opcode = X1E_NPU_GOP_RESIZE;
            gop.n_inputs = 1u; gop.in[0] = tin.tid; gop.out = out_tid;
            gop.p[0] = (op.resizeMode == 0u) ? 1u : 0u; // 1=nearest, 0=bilinear
            gop.p[1] = Nb; gop.p[2] = C; gop.p[3] = Hi; gop.p[4] = Wi;
            gop.p[5] = Ho; gop.p[6] = Wo; gop.p[7] = op.alignCorners ? 1u : 0u;
            g_ops.push_back(gop);
            TensorMeta out_tm = tin;
            out_tm.tid = out_tid; out_tm.dims[2] = Ho; out_tm.dims[3] = Wo;
            out_tm.raw_dims[1] = Ho; out_tm.raw_dims[2] = Wo;
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        if (op.kind == MpsOpKind::SoftMax) {
            if (op.in_tensors.empty()) X1E_NPU_CFAIL("softmax empty inputs idx=%zu", oi);
            auto it = tmap.find(op.in_tensors[0]);
            if (it == tmap.end()) X1E_NPU_CFAIL("softmax missing input idx=%zu", oi);
            const TensorMeta & tin = it->second;
            const int64_t rnk = (int64_t)tin.rank;
            const int64_t norm_ax = (op.axis < 0) ? (rnk + op.axis) : op.axis;
            uint32_t D = 1u, outer = 1u, inner = 1u;
            if (tin.is_nchw && rnk == 4 && norm_ax == 3) {
                D = tin.dims[1]; outer = tin.dims[0]; inner = tin.dims[2] * tin.dims[3];
            } else if (!tin.is_nchw) {
                for (int64_t i = 0; i < norm_ax; ++i) outer *= tin.dims[i];
                D = tin.dims[norm_ax];
                for (int64_t i = norm_ax + 1; i < rnk; ++i) inner *= tin.dims[i];
            } else {
                X1E_NPU_CFAIL("softmax unsupported axis=%lld nchw=%d rnk=%lld idx=%zu", (long long)norm_ax, (int)tin.is_nchw, (long long)rnk, oi);
            }
            uint16_t out_tid = add_interm(outer * D * inner * 2u, tin.dims[0], tin.dims[1], tin.dims[2], tin.dims[3]);
            x1e_npu_graph_op_t gop{};
            gop.opcode = X1E_NPU_GOP_SOFTMAX;
            gop.n_inputs = 1u; gop.in[0] = tin.tid; gop.out = out_tid;
            gop.p[0] = D; gop.p[1] = outer; gop.p[2] = inner;
            g_ops.push_back(gop);
            TensorMeta out_tm = tin;
            out_tm.tid = out_tid;
            tmap[op.out_tensor] = out_tm;
            continue;
        }

        X1E_NPU_CFAIL("unsupported op kind=%d idx=%zu/%zu", (int)op.kind, oi, rec.ops.size()); // Unsupported op
    }

    // 4. Bind outputs to EXT_BUF (pra[3 + nin + oi])
    for (size_t oi = 0; oi < cg->outputs.size(); ++oi) {
        auto it = tmap.find(cg->outputs[oi].tensor_ptr);
        if (it == tmap.end()) {
            const uintptr_t tp = cg->outputs[oi].tensor_ptr;
            auto pit = prod_idx.find(tp);
            int pkind = (pit != prod_idx.end()) ? (int)rec.ops[pit->second].kind : -1;
            int pcons = (pit != prod_idx.end()) ? (int)consumed_ops.count(pit->second) : -1;
            X1E_NPU_CFAIL("missing output tensor idx=%zu/%zu ptr=0x%llx dims=[%u,%u,%u,%u] pkind=%d pcons=%d tmap=%zu ops=%zu",
                          oi, cg->outputs.size(), (unsigned long long)tp,
                          cg->outputs[oi].dims[0], cg->outputs[oi].dims[1], cg->outputs[oi].dims[2], cg->outputs[oi].dims[3],
                          pkind, pcons, tmap.size(), rec.ops.size());
        }
        const TensorMeta & tm = it->second;
        cg->outputs[oi].is_nchw_conv = tm.is_nchw;
        const uint32_t ext_idx = 3u + (uint32_t)cg->inputs.size() + (uint32_t)oi;
        const uint32_t bytes = (uint32_t)(cg->outputs[oi].elms * 2u);
        uint16_t out_ext = add_ext_io(ext_idx, bytes, tm.dims[0], tm.dims[1], tm.dims[2], tm.dims[3]);
        x1e_npu_graph_op_t cpy{};
        cpy.opcode = X1E_NPU_GOP_RESHAPE_CPY;
        cpy.n_inputs = 1u;
        cpy.in[0] = tm.tid;
        cpy.out = out_ext;
        g_ops.push_back(cpy);
    }

    if (g_tensors.size() > 2048u || g_ops.size() > 2048u) X1E_NPU_CFAIL("too large nT=%zu nOp=%zu", g_tensors.size(), g_ops.size());

    // 5. Liveness-based VTCM Arena + EXT_SCRATCH allocation
    const uint32_t nT = (uint32_t)g_tensors.size();
    std::vector<int> first_use(nT, INT32_MAX), last_use(nT, -1);
    for (int oi = 0; oi < (int)g_ops.size(); ++oi) {
        const auto & gop = g_ops[(size_t)oi];
        if (gop.out < nT) {
            first_use[gop.out] = std::min(first_use[gop.out], oi);
            last_use[gop.out] = std::max(last_use[gop.out], oi);
        }
        for (uint16_t k = 0; k < gop.n_inputs; ++k) {
            if (gop.in[k] < nT) {
                first_use[gop.in[k]] = std::min(first_use[gop.in[k]], oi);
                last_use[gop.in[k]] = std::max(last_use[gop.in[k]], oi);
            }
        }
    }

    const uint32_t vtcm_limit = 5632u * 1024u;
    struct FreeBlk { uint32_t off; uint32_t sz; };
    std::vector<FreeBlk> vtcm_free, ext_free;
    uint32_t vtcm_cursor = 0u, ext_cursor = 0u;
    struct Active { bool in_vtcm; uint32_t off; uint32_t sz; int last; };
    std::vector<Active> actives;

    auto release_expired = [&](int cur_oi) {
        for (size_t i = 0; i < actives.size();) {
            if (actives[i].last < cur_oi) {
                auto & fl = actives[i].in_vtcm ? vtcm_free : ext_free;
                fl.push_back({ actives[i].off, actives[i].sz });
                actives[i] = actives.back();
                actives.pop_back();
            } else {
                ++i;
            }
        }
    };
    auto alloc_pool = [&](std::vector<FreeBlk> & fl, uint32_t & cursor, uint32_t sz) -> uint32_t {
        for (size_t i = 0; i < fl.size(); ++i) {
            if (fl[i].sz >= sz) {
                uint32_t off = fl[i].off;
                if (fl[i].sz > sz) { fl[i].off += sz; fl[i].sz -= sz; }
                else { fl[i] = fl.back(); fl.pop_back(); }
                return off;
            }
        }
        uint32_t off = cursor;
        cursor += sz;
        return off;
    };

    for (int oi = 0; oi < (int)g_ops.size(); ++oi) {
        release_expired(oi);
        const uint16_t tid = g_ops[(size_t)oi].out;
        if (tid >= nT || g_tensors[tid].loc != X1E_NPU_TLOC_VTCM_ARENA) continue;
        const uint32_t sz = (g_tensors[tid].byte_size + 127u) & ~127u;
        bool use_vtcm = false;
        for (const auto & b : vtcm_free) { if (b.sz >= sz) { use_vtcm = true; break; } }
        if (!use_vtcm && vtcm_cursor + sz <= vtcm_limit) use_vtcm = true;
        if (use_vtcm) {
            uint32_t off = alloc_pool(vtcm_free, vtcm_cursor, sz);
            g_tensors[tid].loc = X1E_NPU_TLOC_VTCM_ARENA;
            g_tensors[tid].byte_offset = off;
            actives.push_back({ true, off, sz, last_use[tid] });
        } else {
            uint32_t off = alloc_pool(ext_free, ext_cursor, sz);
            g_tensors[tid].loc = X1E_NPU_TLOC_EXT_BUF;
            g_tensors[tid].ext_idx = 2u; // scratch_buf
            g_tensors[tid].byte_offset = off;
            actives.push_back({ false, off, sz, last_use[tid] });
        }
    }

    // Hard safety cap against OOM/extreme spill (performance routing handled dynamically by warm benchmark)
    const char *max_ext_env = getenv("NM_V2_NPU_MAX_EXT_MB");
    const uint32_t max_ext_bytes = (max_ext_env && atoi(max_ext_env) > 0)
        ? (uint32_t)atoi(max_ext_env) * 1024u * 1024u
        : (128u * 1024u * 1024u);
    if (ext_cursor > max_ext_bytes) {
        X1E_NPU_CFAIL("skip extreme DDR spill ext=%uKB > %uMB", ext_cursor / 1024u, max_ext_bytes / (1024u * 1024u));
    }

    // 5b. Cross-layer cascade tagging (resv on the group's first op; see x1e_npu.h X1E_NPU_OP_RESV_CASCADE_*)
    uint32_t n_cascade = 0u;
    if (cascade_enabled()) {
        std::vector<uint32_t> ncons(nT, 0u);
        for (const auto & gop : g_ops)
            for (uint16_t k = 0; k < gop.n_inputs && k < 4u; ++k)
                if (gop.in[k] < nT) ncons[gop.in[k]]++;
        auto fp16_plain = [&](uint16_t t) { return t < nT && g_tensors[t].dtype == X1E_NPU_DTYPE_FP16; };
        auto is_pw = [&](const x1e_npu_graph_op_t & o) {
            if (o.opcode != X1E_NPU_GOP_CONV2D_F16 || o.n_inputs < 2u || o.out >= nT || o.in[1] >= nT) return false;
            if (o.p[0] != 1u || o.p[5] != 1u || o.p[6] != 1u || o.p[7] > 1u || o.p[8] > 1u || o.p[9] || o.p[10] || o.p[11] > 1u) return false;
            if (((uint32_t)o.flags & ~(uint32_t)X1E_NPU_CONV_FLAG_A_PREPACKED) != 0u) return false;
            if (!fp16_plain(o.in[0]) || !fp16_plain(o.out)) return false;
            const uint32_t wdt = g_tensors[o.in[1]].dtype;
            if (wdt == X1E_NPU_DTYPE_HMX_F16_PREPACK || wdt == X1E_NPU_DTYPE_HMX_TILE_NC) return false;
            return o.p[1] >= 1u && o.p[1] <= 2048u;
        };
        auto is_dw = [&](const x1e_npu_graph_op_t & o) {
            if (o.opcode != X1E_NPU_GOP_DWCONV3_F16 || o.n_inputs < 2u || (o.flags & X1E_NPU_FLAG_NHWC)) return false;
            const uint32_t s = o.p[3] ? o.p[3] : 1u, pad = o.p[4], W = o.p[2], Wo = o.p[6];
            if (o.p[7] > 1u || o.p[0] < 4u || (s != 1u && s != 2u) || pad > 1u || !Wo || !o.p[5]) return false;
            if ((Wo - 1u) * s + 2u > W + pad + 1u) return false;
            return fp16_plain(o.in[0]) && fp16_plain(o.out);
        };
        auto in_ddr = [&](uint16_t t) { return t < nT && g_tensors[t].loc == X1E_NPU_TLOC_EXT_BUF; };
        std::vector<uint8_t> claimed(g_ops.size(), 0u);
        for (size_t i = 0; i < g_ops.size(); ++i) {
            const auto & dw = g_ops[i];
            if (claimed[i] || !is_dw(dw)) continue;
            const uint32_t C = dw.p[0], H = dw.p[1], W = dw.p[2], Ho = dw.p[5], Wo = dw.p[6];
            bool pre = false, post = false;
            if (i > 0 && !claimed[i - 1]) {
                const auto & a = g_ops[i - 1];
                pre = is_pw(a) && a.out == dw.in[0] && ncons[dw.in[0]] == 1u && a.p[4] == C && a.p[2] == H && a.p[3] == W;
            }
            if (i + 1 < g_ops.size()) {
                const auto & b = g_ops[i + 1];
                post = is_pw(b) && b.in[0] == dw.out && ncons[dw.out] == 1u && b.p[1] == C && b.p[2] == Ho && b.p[3] == Wo;
            }
            // Lab (gb7-prof-103616): fusing an edge whose intermediate already sits in VTCM only adds per-band
            // GEMM overhead (+40..+240 us per group), so only edges through DDR are fused.
            // Lab (gb7-prof-103847): a POST-only group whose DW input already sits in VTCM loses the dedicated
            // small-map DW kernel (+175 us); a PRE-only stride-2 group breaks even or loses (+0..+59 us).
            pre = pre && in_ddr(dw.in[0]);
            post = post && in_ddr(dw.out);
            if (!pre && post && !in_ddr(dw.in[0])) post = false;
            if (pre && !post && (dw.p[3] ? dw.p[3] : 1u) != 1u) pre = false;
            if (!pre && !post) continue;
            const size_t first = pre ? i - 1 : i;
            g_ops[first].resv = (uint16_t)(0xC000u | (pre ? 1u : 0u) | (post ? 2u : 0u));
            if (pre) claimed[i - 1] = 1u;
            claimed[i] = 1u;
            if (post) claimed[i + 1] = 1u;
            ++n_cascade;
        }
    }

    // 6. Serialize plan & allocate CDSP buffers
    const size_t plan_sz = sizeof(x1e_npu_graph_hdr_t)
                         + g_tensors.size() * sizeof(x1e_npu_graph_tensor_t)
                         + g_ops.size() * sizeof(x1e_npu_graph_op_t);

    std::lock_guard<std::mutex> lk(ctx.mu);
    if (!ctx.ensure_ready_locked()) X1E_NPU_CFAIL("ensure_ready_locked failed");
    if (!alloc_cdsp_buf(ctx, plan_sz, X1E_NPU_MEM_STATIC_RO, &cg->plan_buf)) X1E_NPU_CFAIL("alloc plan failed (%zu)", plan_sz);
    if (!alloc_cdsp_buf(ctx, std::max<size_t>(4096u, wt_data.size()), X1E_NPU_MEM_STATIC_RO, &cg->wt_buf)) X1E_NPU_CFAIL("alloc wt failed (%zu)", wt_data.size());
    if (!alloc_cdsp_buf(ctx, std::max<size_t>(4096u, ext_cursor), X1E_NPU_MEM_DSP_ONLY, &cg->scratch_buf)) X1E_NPU_CFAIL("alloc scratch failed (%u)", ext_cursor);

    for (auto & s : cg->inputs) {
        if (!alloc_cdsp_buf(ctx, s.elms * 2u, 0u, &s.buf)) X1E_NPU_CFAIL("alloc input failed (%zu)", s.elms * 2u);
    }
    for (auto & s : cg->outputs) {
        if (!alloc_cdsp_buf(ctx, s.elms * 2u, 0u, &s.buf)) X1E_NPU_CFAIL("alloc output failed (%zu)", s.elms * 2u);
    }

    x1e_npu_graph_hdr_t hdr{};
    hdr.magic = X1E_NPU_GRAPH_MAGIC;
    hdr.version = 1u;
    hdr.n_tensors = (uint32_t)g_tensors.size();
    hdr.n_ops = (uint32_t)g_ops.size();
    hdr.arena_bytes = vtcm_cursor;

    uint8_t *p = static_cast<uint8_t *>(cg->plan_buf.cpu_ptr);
    memcpy(p, &hdr, sizeof(hdr));
    p += sizeof(hdr);
    memcpy(p, g_tensors.data(), g_tensors.size() * sizeof(x1e_npu_graph_tensor_t));
    p += g_tensors.size() * sizeof(x1e_npu_graph_tensor_t);
    memcpy(p, g_ops.data(), g_ops.size() * sizeof(x1e_npu_graph_op_t));
    if (!wt_data.empty()) memcpy(cg->wt_buf.cpu_ptr, wt_data.data(), wt_data.size());

    cg->compiled = true;
    cg->vtcm_bytes = vtcm_cursor;
    cg->ext_bytes = ext_cursor;
    cg->wt_bytes = (uint32_t)wt_data.size();
    cg->n_ops = (uint32_t)g_ops.size();
    cg->n_cascade = n_cascade;
    if (prof_npu_enabled()) { cg->dbg_ops = g_ops; cg->dbg_tensors = g_tensors; }
    rec.compiled = std::move(cg);
    return true;
}

static inline bool exec_compiled_graph(CompiledMpsGraph & cg, id feeds, id resultsDict, NpuOffloadCtx & ctx,
                                       double *t_split = nullptr) {
    const double ts0 = t_split ? monotonic_ms_now() : 0.0;
    SEL sObjForKey = sel_registerName("objectForKey:");
    for (auto & s : cg.inputs) {
        id fd = ((id(*)(id, SEL, id))objc_msgSend)(feeds, sObjForKey, (__bridge id)(void *)s.tensor_ptr);
        id<MTLBuffer> buf = fd ? objc_getAssociatedObject(fd, &kTensorDataBufAssocKey) : nil;
        if (!buf || !buf.contents) return false;
        const float *src = static_cast<const float *>(buf.contents);
        uint16_t *dst = static_cast<uint16_t *>(s.buf.cpu_ptr);
        if (s.is_nchw_conv) {
            convert_nhwc_f32_to_nchw_f16(src, dst, s.dims[0], s.dims[1], s.dims[2], s.dims[3]);
        } else {
            for (size_t i = 0; i < s.elms; ++i) dst[i] = f32_to_f16_bits(src[i]);
        }
    }

    std::vector<x1e_npu_arg_t> args;
    args.reserve(3u + cg.inputs.size() + cg.outputs.size());
    args.push_back({ nullptr, cg.plan_buf.size, cg.plan_buf.buf_id, 0u });
    args.push_back({ nullptr, cg.wt_buf.size, cg.wt_buf.buf_id, 0u });
    args.push_back({ nullptr, cg.scratch_buf.size, cg.scratch_buf.buf_id, 0u });
    for (const auto & s : cg.inputs)  args.push_back({ nullptr, s.buf.size, s.buf.buf_id, 0u });
    for (const auto & s : cg.outputs) args.push_back({ nullptr, s.buf.size, s.buf.buf_id, 0u });

    const uint32_t n_in = 3u + (uint32_t)cg.inputs.size();
    const uint32_t n_out = (uint32_t)cg.outputs.size();
    const uint32_t sc = X1E_NPU_SKEL_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, n_in, n_out);

    const double ts1 = t_split ? monotonic_ms_now() : 0.0;
    {
        std::lock_guard<std::mutex> lk(ctx.mu);
        if (!ctx.ensure_ready_locked()) return false;
        if (ctx.api.invoke(ctx.sess, ctx.skel, sc, args.data(), 10000u) != 0) return false;
    }
    const double ts2 = t_split ? monotonic_ms_now() : 0.0;

    for (auto & s : cg.outputs) {
        id rd = ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, (__bridge id)(void *)s.tensor_ptr);
        id<MTLBuffer> buf = rd ? objc_getAssociatedObject(rd, &kTensorDataBufAssocKey) : nil;
        if (!buf || !buf.contents) return false;
        const uint16_t *src = static_cast<const uint16_t *>(s.buf.cpu_ptr);
        float *dst = static_cast<float *>(buf.contents);
        if (s.is_nchw_conv) {
            convert_nchw_f16_to_nhwc_f32(src, dst, s.dims[0], s.dims[3], s.dims[1], s.dims[2]);
        } else {
            for (size_t i = 0; i < s.elms; ++i) dst[i] = f16_bits_to_f32(src[i]);
        }
    }
    if (t_split) {
        const double ts3 = monotonic_ms_now();
        t_split[0] = ts1 - ts0; t_split[1] = ts2 - ts1; t_split[2] = ts3 - ts2;
    }
    return true;
}

#include "X1EMpsGraphNpuProfile.hpp"

template <typename OrigFn>
static inline bool try_run_mpsgraph_npu(id graph, id queue, id feeds, id targetOps, id resultsDict, id execDesc, OrigFn origCall) {
    if (!offload_enabled() || !graph || !queue || !feeds || !resultsDict) return false;
    if (execDesc) {
        SEL sWait = sel_registerName("waitUntilCompleted");
        SEL sComp = sel_registerName("completionHandler");
        SEL sSched = sel_registerName("scheduledHandler");
        BOOL wuc = [execDesc respondsToSelector:sWait] ? ((BOOL(*)(id, SEL))objc_msgSend)(execDesc, sWait) : YES;
        id ch = [execDesc respondsToSelector:sComp] ? ((id(*)(id, SEL))objc_msgSend)(execDesc, sComp) : nil;
        id sh = [execDesc respondsToSelector:sSched] ? ((id(*)(id, SEL))objc_msgSend)(execDesc, sSched) : nil;
        if (!wuc || ch != nil || sh != nil) {
            static std::atomic<int> sEdLog{0};
            if (stats_enabled() && sEdLog.fetch_add(1) < 3) {
                fprintf(stderr, "[NM-V2-NPU] SKIP execDesc wuc=%d comp=%p sched=%p\n", (int)wuc, (__bridge void *)ch, (__bridge void *)sh);
                fflush(stderr);
            }
            return false;
        }
    }

    auto rec = get_or_create_graph_rec(graph);
    if (!rec) return false;
    std::lock_guard<std::mutex> glk(rec->mu);
    if (rec->compiled && rec->compiled->failed) return false;

    NpuOffloadCtx & ctx = NpuOffloadCtx::instance();
    if (!rec->compiled) {
        if (!compile_recorded_graph(*rec, feeds, resultsDict, ctx)) {
            auto fcg = std::make_shared<CompiledMpsGraph>();
            fcg->failed = true;
            rec->compiled = std::move(fcg);
            return false;
        }
    }
    auto & cg = *rec->compiled;
    if (cg.route == NpuRouteState::UseGpu) return false;

    auto sync_queue = [&]() {
        id cb = ((id(*)(id, SEL))objc_msgSend)(queue, sel_registerName("commandBuffer"));
        if (cb) {
            ((void(*)(id, SEL))objc_msgSend)(cb, sel_registerName("commit"));
            ((void(*)(id, SEL))objc_msgSend)(cb, sel_registerName("waitUntilCompleted"));
        }
    };

    if (cg.route == NpuRouteState::NeedDualCheck) {
        if (!verify_npu_enabled()) {
            if (route_force_npu()) {
                cg.route = NpuRouteState::UseNpu;
            } else {
                origCall();
                cg.route = NpuRouteState::NeedGpuWarm;
                return true;
            }
        } else {
            const double tg0 = monotonic_ms_now();
            origCall();
            const double gpu_ms = monotonic_ms_now() - tg0;

            SEL sObjForKey = sel_registerName("objectForKey:");
            std::vector<std::vector<float>> gpu_refs(cg.outputs.size());
            for (size_t i = 0; i < cg.outputs.size(); ++i) {
                id rd = ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, (__bridge id)(void *)cg.outputs[i].tensor_ptr);
                id<MTLBuffer> buf = rd ? objc_getAssociatedObject(rd, &kTensorDataBufAssocKey) : nil;
                if (!buf || !buf.contents) {
                    cg.failed = true; cg.route = NpuRouteState::UseGpu; cg.release_cdsp_bufs(ctx);
                    return true;
                }
                gpu_refs[i].resize(cg.outputs[i].elms);
                memcpy(gpu_refs[i].data(), buf.contents, cg.outputs[i].elms * 4u);
            }

            sync_queue();
            const double tn0 = monotonic_ms_now();
            if (!exec_compiled_graph(cg, feeds, resultsDict, ctx)) {
                if (stats_enabled()) { fprintf(stderr, "[NM-V2-NPU] EXEC_FAIL verify GRAPH#%u\n", rec->id); fflush(stderr); }
                for (size_t i = 0; i < cg.outputs.size(); ++i) {
                    id rd = ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, (__bridge id)(void *)cg.outputs[i].tensor_ptr);
                    id<MTLBuffer> buf = rd ? objc_getAssociatedObject(rd, &kTensorDataBufAssocKey) : nil;
                    if (buf && buf.contents) memcpy(buf.contents, gpu_refs[i].data(), cg.outputs[i].elms * 4u);
                }
                cg.failed = true; cg.route = NpuRouteState::UseGpu; cg.release_cdsp_bufs(ctx);
                return true;
            }
            const double npu_ms = monotonic_ms_now() - tn0;

            double min_cos = 1.0, max_abs = 0.0, max_rel_l2 = 0.0;
            int nan_cnt = 0;
            for (size_t i = 0; i < cg.outputs.size(); ++i) {
                id rd = ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, (__bridge id)(void *)cg.outputs[i].tensor_ptr);
                id<MTLBuffer> buf = rd ? objc_getAssociatedObject(rd, &kTensorDataBufAssocKey) : nil;
                const float *np = static_cast<const float *>(buf.contents);
                const float *gp = gpu_refs[i].data();
                double dot = 0.0, ng = 0.0, nn = 0.0, diff2 = 0.0;
                for (size_t k = 0; k < cg.outputs[i].elms; ++k) {
                    float a = gp[k], b = np[k];
                    if (!std::isfinite(b)) { nan_cnt++; continue; }
                    dot += (double)a * (double)b;
                    ng += (double)a * (double)a;
                    nn += (double)b * (double)b;
                    double d = (double)a - (double)b;
                    diff2 += d * d;
                    max_abs = std::max(max_abs, std::fabs(d));
                }
                double cos_v = (ng > 0.0 && nn > 0.0) ? (dot / (std::sqrt(ng) * std::sqrt(nn))) : 1.0;
                double rl2 = (ng > 0.0) ? std::sqrt(diff2 / ng) : std::sqrt(diff2);
                min_cos = std::min(min_cos, cos_v);
                max_rel_l2 = std::max(max_rel_l2, rl2);
            }
            const bool pass = (nan_cnt == 0 && min_cos >= 0.998 && max_rel_l2 <= 0.05);
            if (stats_enabled()) {
                fprintf(stderr,
                        "[NM-V2-NPU] VERIFY GRAPH#%u ops=%u wt=%.2fMB vtcm=%uKB ext=%uKB | cos=%.6f max_abs=%.5f rel_l2=%.5f nan=%d | gpu=%.2fms npu=%.2fms -> %s\n",
                        rec->id, cg.n_ops, (double)cg.wt_bytes / (1024.0 * 1024.0),
                        cg.vtcm_bytes / 1024u, cg.ext_bytes / 1024u,
                        min_cos, max_abs, max_rel_l2, nan_cnt, gpu_ms, npu_ms, pass ? "PASS" : "FAIL");
                fflush(stderr);
            }
            if (!pass) {
                for (size_t i = 0; i < cg.outputs.size(); ++i) {
                    id rd = ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, (__bridge id)(void *)cg.outputs[i].tensor_ptr);
                    id<MTLBuffer> buf = rd ? objc_getAssociatedObject(rd, &kTensorDataBufAssocKey) : nil;
                    if (buf && buf.contents) memcpy(buf.contents, gpu_refs[i].data(), cg.outputs[i].elms * 4u);
                }
                cg.failed = true; cg.route = NpuRouteState::UseGpu; cg.release_cdsp_bufs(ctx);
                return true; // origCall already ran and outputs restored
            }
            if (prof_npu_enabled()) profile_compiled_graph(cg, feeds, resultsDict, ctx, rec->id);
            cg.verified = true;
            cg.npu_first_ms = npu_ms;
            cg.npu_calls++;
            cg.npu_sum_ms += npu_ms;
            cg.route = route_force_npu() ? NpuRouteState::UseNpu : NpuRouteState::NeedGpuWarm;
            return true;
        }
    }

    if (cg.route == NpuRouteState::NeedGpuWarm) {
        const double tg0 = monotonic_ms_now();
        origCall();
        cg.gpu_warm_ms = monotonic_ms_now() - tg0;
        if (cg.npu_first_ms > 0.0 && cg.npu_first_ms > cg.gpu_warm_ms * 3.0) {
            if (stats_enabled()) {
                const double ratio = cg.gpu_warm_ms / std::max(cg.npu_first_ms, 0.001);
                fprintf(stderr, "[NM-V2-NPU] ROUTE GRAPH#%u gpu_warm=%.2fms npu_first=%.2fms -> GPU (fast-reject %.2fx)\n",
                        rec->id, cg.gpu_warm_ms, cg.npu_first_ms, ratio);
                fflush(stderr);
            }
            cg.route = NpuRouteState::UseGpu;
            cg.release_cdsp_bufs(ctx);
            return true;
        }
        cg.route = NpuRouteState::NeedNpuWarm;
        return true;
    }

    sync_queue();
    const double tn0 = monotonic_ms_now();
    if (!exec_compiled_graph(cg, feeds, resultsDict, ctx)) {
        if (stats_enabled()) { fprintf(stderr, "[NM-V2-NPU] EXEC_FAIL run GRAPH#%u -> GPU\n", rec->id); fflush(stderr); }
        cg.failed = true;
        cg.route = NpuRouteState::UseGpu;
        cg.release_cdsp_bufs(ctx);
        return false;
    }
    const double npu_ms = monotonic_ms_now() - tn0;
    cg.npu_calls++;
    cg.npu_sum_ms += npu_ms;

    if (cg.route == NpuRouteState::NeedNpuWarm) {
        cg.npu_warm_ms = npu_ms;
        const bool pick_npu = (cg.npu_warm_ms <= cg.gpu_warm_ms * route_speedup_ratio());
        if (stats_enabled()) {
            const double ratio = cg.gpu_warm_ms / std::max(cg.npu_warm_ms, 0.001);
            fprintf(stderr, "[NM-V2-NPU] ROUTE GRAPH#%u gpu_warm=%.2fms npu_warm=%.2fms -> %s (%.2fx)\n",
                    rec->id, cg.gpu_warm_ms, cg.npu_warm_ms, pick_npu ? "NPU" : "GPU", ratio);
            fflush(stderr);
        }
        if (pick_npu) {
            cg.route = NpuRouteState::UseNpu;
        } else {
            cg.route = NpuRouteState::UseGpu;
            cg.release_cdsp_bufs(ctx);
        }
    }
    return true;
}
