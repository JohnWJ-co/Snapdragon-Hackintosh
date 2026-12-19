/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * X1EMpsGraphNpuProfile.hpp: per-op CDSP timing for compiled MPSGraph -> EXEC_GRAPH plans.
 *
 * Enabled with NM_V2_NPU_PROF=1 (off by default). After a graph passes DualCheck, it runs the
 * plan NM_V2_NPU_PROF_ITERS more times (default 3) with skel PROF_CTRL (method 11) on, then
 * prints one line per op plus per-opcode / per-memory-class summaries. Purpose: split the
 * end-to-end NPU time into "DDR spill" vs "slow kernel" before investing in spatial tiling.
 *
 * Included from X1EMpsGraphNpuCompiler.hpp inside `namespace x1e_metal_npu`.
 */

#define X1E_NPU_SKEL_METHOD_PROF_CTRL_MPS 11u

static inline const char *prof_opcode_name(uint16_t op) {
    switch (op) {
    case 1u: return "GEMM";
    case 3u: return "CONV2D";
    case 4u: return "DWCONV3";
    case 5u: return "BINARY";
    case 6u: return "UNARY";
    case 7u: return "NORM";
    case 8u: return "SOFTMAX";
    case 9u: return "POOL";
    case 10u: return "RESIZE";
    case 11u: return "CONCAT";
    case 12u: return "RESHAPE";
    case 13u: return "TRANSP";
    case 17u: return "REDUCE";
    case 20u: return "PAD";
    default: return "OP?";
    }
}

/* Memory class of a tensor: V = VTCM arena, S = DDR scratch (spill), W = weights, I = graph I/O. */
static inline char prof_loc_char(const x1e_npu_graph_tensor_t & t) {
    if (t.loc == X1E_NPU_TLOC_VTCM_ARENA) return 'V';
    if (t.ext_idx == 1u) return 'W';
    if (t.ext_idx == 2u) return 'S';
    return 'I';
}

static inline bool prof_ctrl(NpuOffloadCtx & ctx, uint32_t cmd, uint32_t *out, size_t out_words) {
    std::lock_guard<std::mutex> lk(ctx.mu);
    if (!ctx.ensure_ready_locked()) return false;
    x1e_npu_arg_t a[2] = {
        { &cmd, sizeof(cmd), 0u, 0u },
        { out, out_words * sizeof(uint32_t), 0u, 0u },
    };
    const uint32_t n_out = out ? 1u : 0u;
    const uint32_t sc = X1E_NPU_SKEL_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_PROF_CTRL_MPS, 1u, n_out);
    return ctx.api.invoke(ctx.sess, ctx.skel, sc, a, 5000u) == 0;
}

/* Rough work model per op: MACs (conv only) and activation bytes touched (in + out). */
static inline void prof_op_work(const CompiledMpsGraph & cg, const x1e_npu_graph_op_t & op,
                                double & macs, double & act_bytes, double & wt_bytes) {
    macs = 0.0; act_bytes = 0.0; wt_bytes = 0.0;
    const auto & T = cg.dbg_tensors;
    const size_t nT = T.size();
    if (op.out < nT) act_bytes += T[op.out].byte_size;
    for (uint16_t k = 0; k < op.n_inputs && k < 4u; ++k) {
        if (op.in[k] >= nT) continue;
        const auto & t = T[op.in[k]];
        if (t.loc != X1E_NPU_TLOC_VTCM_ARENA && t.ext_idx == 1u) wt_bytes += t.byte_size;
        else act_bytes += t.byte_size;
    }
    if (op.out >= nT) return;
    const auto & to = T[op.out];
    const double out_elms = (double)std::max(1u, to.dims[0]) * std::max(1u, to.dims[1]) *
                            std::max(1u, to.dims[2]) * std::max(1u, to.dims[3]);
    if (op.opcode == X1E_NPU_GOP_CONV2D_F16) {
        const uint32_t Ci = op.p[1], KH = op.p[5], KW = op.p[6], g = op.p[11] ? op.p[11] : 1u;
        macs = out_elms * (double)(Ci / g) * KH * KW;
    } else if (op.opcode == X1E_NPU_GOP_DWCONV3_F16) {
        macs = out_elms * 9.0;
    }
}

static inline void profile_compiled_graph(CompiledMpsGraph & cg, id feeds, id resultsDict, NpuOffloadCtx & ctx, uint32_t gid) {
    if (cg.dbg_ops.empty()) return;
    const char *it_env = getenv("NM_V2_NPU_PROF_ITERS");
    int iters = (it_env && atoi(it_env) > 0) ? atoi(it_env) : 3;
    if (iters > 20) iters = 20;

    const size_t nops = cg.dbg_ops.size();
    std::vector<double> op_us_sum(nops, 0.0), op_us_min(nops, 1e30);
    std::vector<uint32_t> buf(2u + 1024u, 0u);
    double split_sum[3] = { 0.0, 0.0, 0.0 };
    double dsp_total_sum = 0.0;
    int ok_iters = 0;

    for (int it = 0; it < iters; ++it) {
        if (!prof_ctrl(ctx, 1u, nullptr, 0u)) break;
        double split[3] = { 0.0, 0.0, 0.0 };
        if (!exec_compiled_graph(cg, feeds, resultsDict, ctx, split)) break;
        std::fill(buf.begin(), buf.end(), 0u);
        if (!prof_ctrl(ctx, 2u, buf.data(), buf.size())) break;
        const uint32_t n = std::min<uint32_t>(buf[0], (uint32_t)std::min<size_t>(nops, 1024u));
        for (uint32_t i = 0; i < n; ++i) {
            op_us_sum[i] += buf[2u + i];
            op_us_min[i] = std::min(op_us_min[i], (double)buf[2u + i]);
        }
        dsp_total_sum += buf[1];
        for (int k = 0; k < 3; ++k) split_sum[k] += split[k];
        ok_iters++;
    }
    prof_ctrl(ctx, 0u, nullptr, 0u);
    if (ok_iters == 0) {
        fprintf(stderr, "[NM-V2-NPU] PROF GRAPH#%u failed (PROF_CTRL or exec error)\n", gid);
        fflush(stderr);
        return;
    }

    const double inv = 1.0 / ok_iters;
    fprintf(stderr,
            "[NM-V2-NPU] PROF GRAPH#%u iters=%d ops=%zu cascade=%u vtcm=%uKB ext=%uKB | host_in=%.2fms rpc=%.2fms host_out=%.2fms | dsp_total=%.2fms\n",
            gid, ok_iters, nops, cg.n_cascade, cg.vtcm_bytes / 1024u, cg.ext_bytes / 1024u,
            split_sum[0] * inv, split_sum[1] * inv, split_sum[2] * inv, dsp_total_sum * inv / 1000.0);

    struct Agg { double us = 0.0, macs = 0.0, bytes = 0.0; uint32_t n = 0; };
    std::map<std::string, Agg> by_op, by_mem;
    const auto & T = cg.dbg_tensors;
    uint32_t casc_left = 0u;
    std::string casc_key;
    for (size_t i = 0; i < nops; ++i) {
        const auto & op = cg.dbg_ops[i];
        if ((op.resv & 0xF000u) == 0xC000u) {
            const bool pre = (op.resv & 1u) != 0u, post = (op.resv & 2u) != 0u;
            casc_left = 1u + (pre ? 1u : 0u) + (post ? 1u : 0u);
            casc_key = std::string("CASCADE ") + (pre ? "pw+" : "") + "dw" + (post ? "+pw" : "");
        }
        const double us = op_us_sum[i] * inv;
        double macs, ab, wb;
        prof_op_work(cg, op, macs, ab, wb);
        char locs[8] = { 0 };
        int nl = 0;
        bool any_spill = false;
        for (uint16_t k = 0; k < op.n_inputs && k < 4u; ++k) {
            if (op.in[k] >= T.size()) continue;
            const char c = prof_loc_char(T[op.in[k]]);
            if (c == 'W') continue;
            if (c == 'S') any_spill = true;
            if (nl < 4) locs[nl++] = c;
        }
        const char oc = (op.out < T.size()) ? prof_loc_char(T[op.out]) : '?';
        if (oc == 'S') any_spill = true;
        const x1e_npu_graph_tensor_t *to = (op.out < T.size()) ? &T[op.out] : nullptr;
        const double gmacs = (us > 0.0) ? macs / (us * 1e3) : 0.0;
        const double gbps = (us > 0.0) ? ab / (us * 1e3) : 0.0;
        fprintf(stderr,
                "[NM-V2-NPU] PROF GRAPH#%u op=%3zu %-8s us=%8.1f min=%8.1f in=%-3s out=%c dims=[%u,%u,%u,%u] "
                "p=[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u] fl=0x%x act=%u MMAC=%.1f GMAC/s=%.1f actMB=%.2f GB/s=%.2f%s\n",
                gid, i, prof_opcode_name(op.opcode), us, op_us_min[i] < 1e29 ? op_us_min[i] : 0.0, locs, oc,
                to ? to->dims[0] : 0u, to ? to->dims[1] : 0u, to ? to->dims[2] : 0u, to ? to->dims[3] : 0u,
                op.p[0], op.p[1], op.p[2], op.p[3], op.p[4], op.p[5], op.p[6], op.p[7], op.p[8], op.p[9], op.p[10], op.p[11],
                (unsigned)op.flags, (unsigned)op.act, macs / 1e6, gmacs, ab / (1024.0 * 1024.0), gbps,
                casc_left ? " [cascade]" : "");

        std::string key = prof_opcode_name(op.opcode);
        if (op.opcode == X1E_NPU_GOP_CONV2D_F16) {
            const uint32_t KH = op.p[5], sh = op.p[7] ? op.p[7] : 1u, g = op.p[11] ? op.p[11] : 1u;
            char kb[48];
            snprintf(kb, sizeof(kb), "CONV2D k%u s%u%s%s", KH, sh, g > 1u ? " grp" : "",
                     (op.flags & X1E_NPU_CONV_FLAG_IG3) ? " ig3" : ((op.flags & X1E_NPU_CONV_FLAG_A_PREPACKED) ? " pre" : ""));
            key = kb;
        } else if (op.opcode == X1E_NPU_GOP_DWCONV3_F16) {
            key = (op.p[3] == 2u) ? "DWCONV3 s2" : "DWCONV3 s1";
        }
        if (casc_left) { key = casc_key; --casc_left; }
        Agg & a = by_op[key];
        a.us += us; a.macs += macs; a.bytes += ab; a.n++;
        Agg & m = by_mem[any_spill ? "touches_DDR_spill" : "vtcm_or_io_only"];
        m.us += us; m.macs += macs; m.bytes += ab; m.n++;
    }

    for (const auto & kv : by_op) {
        fprintf(stderr, "[NM-V2-NPU] PROF GRAPH#%u SUM %-22s n=%3u ms=%8.2f GMAC=%.3f GMAC/s=%.1f actMB=%.1f GB/s=%.2f\n",
                gid, kv.first.c_str(), kv.second.n, kv.second.us / 1000.0, kv.second.macs / 1e9,
                kv.second.us > 0.0 ? kv.second.macs / (kv.second.us * 1e3) : 0.0,
                kv.second.bytes / (1024.0 * 1024.0), kv.second.us > 0.0 ? kv.second.bytes / (kv.second.us * 1e3) : 0.0);
    }
    for (const auto & kv : by_mem) {
        fprintf(stderr, "[NM-V2-NPU] PROF GRAPH#%u MEM %-20s n=%3u ms=%8.2f actMB=%.1f GB/s=%.2f\n",
                gid, kv.first.c_str(), kv.second.n, kv.second.us / 1000.0,
                kv.second.bytes / (1024.0 * 1024.0), kv.second.us > 0.0 ? kv.second.bytes / (kv.second.us * 1e3) : 0.0);
    }
    fflush(stderr);
}
