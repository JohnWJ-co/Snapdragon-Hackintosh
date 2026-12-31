/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAneCpuRef.hpp: Clean-room MIL CPU reference & fallback executor using
 * Accelerate (cblas_sgemm) and standard C++17.
 *
 * Serves two purposes:
 *   1. In-daemon CPU fallback and DualProbe accuracy verification inside x1e-aned.
 *   2. Layer-by-layer golden reference tensor dump for bisecting NPU accuracy bugs.
 */
#pragma once

#include "X1EAneCore.hpp"
#include <unordered_set>
#include <Accelerate/Accelerate.h>
#include <dispatch/dispatch.h>

#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <mutex>
#include <numeric>

namespace x1e_ane {

struct CpuTensor {
    std::string dtype = "fp32";
    std::vector<uint32_t> shape;
    std::vector<uint32_t> strides;
    std::vector<float> f32;
    std::vector<int64_t> i64;
    std::string str_val;
    bool is_const = false;

    size_t elms() const {
        if (shape.empty()) return std::max<size_t>(1u, std::max(f32.size(), i64.size()));
        size_t e = 1u;
        for (uint32_t d : shape) e *= (d ? d : 1u);
        return e;
    }

    float at_f(size_t i) const {
        if (i < f32.size()) return f32[i];
        if (i < i64.size()) return (float)i64[i];
        return 0.0f;
    }

    int64_t at_i(size_t i) const {
        if (i < i64.size()) return i64[i];
        if (i < f32.size()) return (int64_t)llroundf(f32[i]);
        return 0;
    }
};

struct CpuProcAst {
    std::string name;
    std::vector<std::string> aliases;
    struct ParamSpec {
        std::string name;
        std::string dtype;
        std::vector<uint32_t> raw_shape; /* 0 = '?' */
        std::vector<uint32_t> default_shape;
        std::vector<uint32_t> strides;
    };
    std::vector<ParamSpec> inputs;
    std::vector<std::string> return_names;
    std::unordered_map<std::string, CpuTensor> consts;
    std::vector<MilCall> calls;
    bool loaded = false;
    struct BnnsConvCache {
        std::mutex mu;
        std::unordered_map<uint64_t, BNNSFilter> filters;
        std::vector<std::vector<float>> free_f32_pool;
        std::vector<float> conv_col_scratch;
        ~BnnsConvCache() { clear(); }
        void clear();
    };
    mutable std::shared_ptr<BnnsConvCache> bnns_cache = std::make_shared<BnnsConvCache>();

    void clear_bnns_cache() const;

    void release_resources(bool keep_metadata = false) {
        clear_bnns_cache();
        consts.clear();
        consts.rehash(0);
        calls.clear();
        calls.shrink_to_fit();
        if (!keep_metadata) {
            inputs.clear();
            inputs.shrink_to_fit();
            return_names.clear();
            return_names.shrink_to_fit();
        }
        loaded = false;
    }
};

struct CpuMilProgram {
    bool valid = false;
    bool is_e5_ane_mil = false;
    std::string fail_reason;
    std::string base_path;
    std::vector<CpuProcAst> procs;
};

using CpuLayerTraceFn = std::function<void(size_t op_idx,
                                           const std::string &op_name,
                                           const std::string &out_name,
                                           const std::vector<uint32_t> &shape,
                                           const float *data,
                                           size_t count)>;

namespace cpu_detail {

struct BnnsMemPool {
    std::mutex mu;
    std::unordered_map<void *, std::pair<size_t, size_t>> live;
    std::vector<std::tuple<void *, size_t, size_t>> freelist;

    static BnnsMemPool &inst() {
        static BnnsMemPool *p = new BnnsMemPool();
        return *p;
    }

    int alloc(void **memptr, size_t alignment, size_t size) {
        if (!memptr) return EINVAL;
        size_t align = std::max<size_t>(alignment, sizeof(void *));
        {
            std::lock_guard<std::mutex> lk(mu);
            for (size_t i = 0; i < freelist.size(); ++i) {
                void *p = std::get<0>(freelist[i]);
                size_t cap = std::get<1>(freelist[i]);
                size_t al = std::get<2>(freelist[i]);
                if (cap >= size && cap <= std::max<size_t>(size * 2u, 4096u) && al >= align && ((uintptr_t)p % align) == 0) {
                    freelist[i] = freelist.back();
                    freelist.pop_back();
                    live[p] = {cap, al};
                    *memptr = p;
                    return 0;
                }
            }
        }
        void *p = nullptr;
        int rc = posix_memalign(&p, align, std::max<size_t>(size, 1u));
        if (rc != 0) return rc;
        {
            std::lock_guard<std::mutex> lk(mu);
            live[p] = {size, align};
        }
        *memptr = p;
        return 0;
    }

    void dealloc(void *p) {
        if (!p) return;
        std::lock_guard<std::mutex> lk(mu);
        auto it = live.find(p);
        if (it == live.end()) {
            ::free(p);
            return;
        }
        auto meta = it->second;
        live.erase(it);
        if (freelist.size() < 512u) {
            freelist.emplace_back(p, meta.first, meta.second);
        } else {
            ::free(p);
        }
    }

    void purge() {
        std::vector<void *> to_free;
        {
            std::lock_guard<std::mutex> lk(mu);
            to_free.reserve(freelist.size());
            for (auto &t : freelist) to_free.push_back(std::get<0>(t));
            freelist.clear();
        }
        for (void *p : to_free) ::free(p);
    }
};

static int bnns_pool_alloc_cb(void **memptr, size_t alignment, size_t size) {
    return BnnsMemPool::inst().alloc(memptr, alignment, size);
}
static void bnns_pool_free_cb(void *memptr) {
    BnnsMemPool::inst().dealloc(memptr);
}

static inline bool has_zero_dim(const std::vector<uint32_t> &sh) {
    for (uint32_t d : sh) if (d == 0u) return true;
    return false;
}

static inline std::vector<uint32_t> compute_strides(const std::vector<uint32_t> &sh) {
    std::vector<uint32_t> st(sh.size(), 1u);
    for (int k = (int)sh.size() - 2; k >= 0; --k) {
        st[(size_t)k] = st[(size_t)k + 1u] * std::max<uint32_t>(1u, sh[(size_t)k + 1u]);
    }
    return st;
}

static inline std::vector<uint32_t> broadcast_shape(const std::vector<uint32_t> &a,
                                                    const std::vector<uint32_t> &b) {
    size_t r = std::max(a.size(), b.size());
    std::vector<uint32_t> out(r, 1u);
    for (size_t k = 0; k < r; ++k) {
        uint32_t da = (k + a.size() >= r) ? a[k + a.size() - r] : 1u;
        uint32_t db = (k + b.size() >= r) ? b[k + b.size() - r] : 1u;
        out[k] = std::max(da, db);
    }
    return out;
}

static inline size_t broadcast_src_idx(size_t out_idx,
                                       const std::vector<uint32_t> &out_sh,
                                       const std::vector<uint32_t> &out_st,
                                       const std::vector<uint32_t> &src_sh,
                                       const std::vector<uint32_t> &src_st) {
    if (src_sh.empty()) return 0u;
    size_t ro = out_sh.size();
    size_t rs = src_sh.size();
    size_t sidx = 0u;
    for (size_t k = 0; k < rs; ++k) {
        size_t ok = k + ro - rs;
        uint32_t coord = (uint32_t)((out_idx / out_st[ok]) % std::max<uint32_t>(1u, out_sh[ok]));
        uint32_t scoord = (src_sh[k] <= 1u) ? 0u : coord;
        sidx += (size_t)scoord * src_st[k];
    }
    return sidx;
}

static inline std::string get_call_arg(const MilCall &c, const char *key) {
    for (const auto &kv : c.args) {
        if (kv.first == key) return kv.second;
    }
    return "";
}

static bool parse_inline_const(const std::string &expr,
                               const std::string &base_path,
                               const std::string &dt_hint,
                               const std::vector<uint32_t> &sh_hint,
                               CpuTensor &out) {
    std::string vraw = trim(expr);
    std::string dt = dt_hint;
    std::vector<uint32_t> sh = sh_hint;
    if (dt.empty()) {
        size_t lp_e = vraw.find('(');
        if (lp_e == std::string::npos) return false;
        if (!parse_tensor_type(vraw.substr(0, lp_e), dt, sh)) return false;
    }
    out.dtype = dt;
    out.shape = sh;
    out.is_const = true;
    out.f32.clear();
    out.i64.clear();
    out.str_val.clear();

    size_t bf = vraw.find("BLOBFILE(");
    if (bf != std::string::npos) {
        uint64_t off = 64u;
        std::string blob_path;
        size_t pp = vraw.find("path", bf);
        if (pp != std::string::npos) {
            size_t q1 = vraw.find('"', pp);
            if (q1 != std::string::npos) {
                size_t q2 = vraw.find('"', q1 + 1);
                if (q2 != std::string::npos && q2 > q1 + 1) {
                    blob_path = vraw.substr(q1 + 1, q2 - q1 - 1);
                }
            }
        }
        size_t op = vraw.find("offset", bf);
        if (op != std::string::npos) {
            size_t lp_o = vraw.find('(', op);
            if (lp_o != std::string::npos) off = strtoull(vraw.c_str() + lp_o + 1, nullptr, 10);
        }
        return load_blobfile_weights(base_path, off, tensor_elms(sh), dt, out.f32, &out.i64, blob_path);
    }

    size_t wp = vraw.find('(');
    size_t wrp = vraw.rfind(')');
    if (wp != std::string::npos && wrp != std::string::npos && wrp > wp &&
        (vraw.rfind("tensor<", 0) == 0 || vraw.rfind("int", 0) == 0 ||
         vraw.rfind("uint", 0) == 0 || vraw.rfind("fp", 0) == 0 ||
         vraw.rfind("bool", 0) == 0 || vraw.rfind("string", 0) == 0)) {
        vraw = trim(vraw.substr(wp + 1, wrp - wp - 1));
    }
    if (dt == "string") {
        out.str_val = unquote(vraw);
    } else {
        parse_numeric_list(vraw, out.f32, out.i64);
    }
    return true;
}

static bool build_cpu_proc_ast(const ParsedMilFunc &fn,
                               const ShapeDict &flex_map,
                               const std::string &base_path,
                               CpuProcAst &proc,
                               std::string &fail_reason) {
    if (fn.return_names.empty()) {
        fail_reason = "cpu ref: no return names";
        return false;
    }
    proc.return_names = fn.return_names;
    if (const char *dr = getenv("X1E_ANE_DBG_RET")) { if (*dr) proc.return_names = { std::string(dr) }; }

    for (const auto &param : split_top_level(fn.sig_params, ',')) {
        size_t sp = param.rfind(' ');
        if (sp == std::string::npos) continue;
        std::string ty = trim(param.substr(0, sp));
        std::string nm = trim(param.substr(sp + 1));
        CpuProcAst::ParamSpec ps;
        ps.name = nm;
        parse_tensor_type(ty, ps.dtype, ps.raw_shape, &ps.strides);
        ps.default_shape = ps.raw_shape;
        if (has_zero_dim(ps.default_shape) || ty.find('?') != std::string::npos) {
            auto it_f = flex_map.find(nm);
            if (it_f != flex_map.end() && it_f->second.size() == ps.raw_shape.size()) {
                ps.default_shape = it_f->second;
            }
        }
        proc.inputs.push_back(std::move(ps));
    }

    auto resolve_c = [&](const std::string &expr, CpuTensor &out) -> bool {
        if (expr.empty()) return false;
        auto it = proc.consts.find(expr);
        if (it != proc.consts.end()) {
            out = it->second;
            return true;
        }
        return parse_inline_const(expr, base_path, "", {}, out);
    };

    for (const auto &raw_stmt : split_top_level(fn.body, ';')) {
        std::string st = trim(raw_stmt);
        if (st.empty() || st.rfind("return", 0) == 0 || st.front() == '}') continue;
        size_t eq = std::string::npos;
        {
            int dp = 0, db = 0, dc = 0, da = 0;
            bool ins = false;
            for (size_t k = 0; k < st.size(); ++k) {
                char ch = st[k];
                if (ch == '"' && (k == 0 || st[k - 1] != '\\')) ins = !ins;
                if (ins) continue;
                if (ch == '(') dp++;
                else if (ch == ')' && dp > 0) dp--;
                else if (ch == '[') db++;
                else if (ch == ']' && db > 0) db--;
                else if (ch == '{') dc++;
                else if (ch == '}' && dc > 0) dc--;
                else if (ch == '<') da++;
                else if (ch == '>' && (k == 0 || st[k - 1] != '-') && da > 0) da--;
                else if (ch == '=' && dp == 0 && db == 0 && dc == 0 && da == 0) {
                    eq = k;
                    break;
                }
            }
        }
        if (eq == std::string::npos) continue;
        std::string lhs = trim(st.substr(0, eq));
        std::string rhs = trim(st.substr(eq + 1));
        if (lhs.size() >= 2 && lhs.front() == '(' && lhs.back() == ')') {
            lhs = trim(lhs.substr(1, lhs.size() - 2));
        }
        auto lhs_parts = split_top_level(lhs, ',');
        std::vector<MilOutSpec> lhs_specs;
        for (const auto &lp_item : lhs_parts) {
            size_t sp = lp_item.rfind(' ');
            if (sp == std::string::npos) continue;
            std::string ot_ty = trim(lp_item.substr(0, sp));
            std::string ot_nm = trim(lp_item.substr(sp + 1));
            std::string ot_dt;
            std::vector<uint32_t> ot_sh, ot_st;
            if (!parse_tensor_type(ot_ty, ot_dt, ot_sh, &ot_st)) continue;
            lhs_specs.push_back({ ot_nm, ot_dt, ot_sh, ot_st });
        }
        if (lhs_specs.empty()) continue;

        bool is_plain_const = (rhs.rfind("const", 0) == 0 &&
                               (rhs.size() == 5 || rhs[5] == '(' || rhs[5] == '[' || isspace((unsigned char)rhs[5])));
        if (is_plain_const) {
            CpuTensor ct;
            size_t lb = rhs.find('['), rb = rhs.rfind(']');
            std::string attrs = (lb != std::string::npos && rb != std::string::npos) ? rhs.substr(lb + 1, rb - lb - 1) : "";
            std::string vraw;
            for (const auto &akv : split_top_level(attrs, ',')) {
                size_t aeq = akv.find('=');
                if (aeq != std::string::npos && trim(akv.substr(0, aeq)) == "val") {
                    vraw = trim(akv.substr(aeq + 1));
                    break;
                }
            }
            if (!parse_inline_const(vraw, base_path, lhs_specs[0].dtype, lhs_specs[0].shape, ct)) {
                fail_reason = "cpu ref const load failed for " + lhs_specs[0].name;
                return false;
            }
            proc.consts[lhs_specs[0].name] = std::move(ct);
            continue;
        }

        size_t lp = rhs.find('(');
        if (lp == std::string::npos) continue;
        size_t rp = std::string::npos;
        {
            int pd = 0;
            bool in_s = false;
            for (size_t k = lp; k < rhs.size(); ++k) {
                char ch = rhs[k];
                if (ch == '"' && (k == 0 || rhs[k - 1] != '\\')) in_s = !in_s;
                if (in_s) continue;
                if (ch == '(') pd++;
                else if (ch == ')' && --pd == 0) { rp = k; break; }
            }
        }
        if (rp == std::string::npos || rp < lp) continue;
        std::string op_name = trim(rhs.substr(0, lp));
        size_t attr_b = op_name.find('[');
        if (attr_b != std::string::npos) op_name = trim(op_name.substr(0, attr_b));
        size_t lang_b = op_name.find('<');
        if (lang_b != std::string::npos) op_name = trim(op_name.substr(0, lang_b));

        MilCall mc;
        mc.out_name = lhs_specs[0].name;
        mc.out_dtype = lhs_specs[0].dtype;
        mc.out_shape = lhs_specs[0].shape;
        mc.out_strides = lhs_specs[0].strides;
        for (size_t k = 1; k < lhs_specs.size(); ++k) mc.extra_outs.push_back(lhs_specs[k]);
        mc.op_name = op_name;

        for (const auto &kv : split_top_level(rhs.substr(lp + 1, rp - lp - 1), ',')) {
            size_t keq = kv.find('=');
            if (keq != std::string::npos) {
                std::string k = trim(kv.substr(0, keq));
                std::string v = trim(kv.substr(keq + 1));
                if (v.rfind("tensor<", 0) == 0 || v.rfind("BLOBFILE(", 0) == 0 ||
                    v.rfind("int", 0) == 0 || v.rfind("uint", 0) == 0 ||
                    v.rfind("fp", 0) == 0 || v.rfind("bool(", 0) == 0 || v.rfind("string(", 0) == 0) {
                    std::string syn = "__cinl_" + std::to_string(proc.calls.size()) + "_" + k;
                    CpuTensor imt;
                    if (parse_inline_const(v, base_path, "", {}, imt)) {
                        proc.consts[syn] = std::move(imt);
                        v = syn;
                    }
                } else if (v.size() >= 2 && v.front() == '(' && v.back() == ')') {
                    auto elems = split_top_level(v.substr(1, v.size() - 2), ',');
                    bool changed = false;
                    for (size_t eidx = 0; eidx < elems.size(); ++eidx) {
                        std::string ev = trim(elems[eidx]);
                        if ((ev.rfind("tensor<", 0) == 0 || ev.rfind("BLOBFILE(", 0) == 0 ||
                             ev.rfind("int", 0) == 0 || ev.rfind("uint", 0) == 0 ||
                             ev.rfind("fp", 0) == 0 || ev.rfind("bool(", 0) == 0 || ev.rfind("string(", 0) == 0) &&
                            ev.find('(') != std::string::npos) {
                            std::string syn = "__cinl_" + std::to_string(proc.calls.size()) + "_" + k + "_" + std::to_string(eidx);
                            CpuTensor imt;
                            if (parse_inline_const(ev, base_path, "", {}, imt)) {
                                proc.consts[syn] = std::move(imt);
                                elems[eidx] = syn;
                                changed = true;
                            }
                        }
                    }
                    if (changed) {
                        std::string nv = "(";
                        for (size_t eidx = 0; eidx < elems.size(); ++eidx) {
                            if (eidx > 0) nv += ", ";
                            nv += elems[eidx];
                        }
                        nv += ")";
                        v = std::move(nv);
                    }
                }
                mc.args.emplace_back(std::move(k), std::move(v));
            }
        }

        if (op_name.rfind("constexpr_", 0) == 0) {
            size_t alb = rhs.find('[', rp);
            if (alb != std::string::npos) {
                int bd = 0;
                bool ins = false;
                size_t arb = std::string::npos;
                for (size_t k = alb; k < rhs.size(); ++k) {
                    char ch = rhs[k];
                    if (ch == '"' && (k == 0 || rhs[k - 1] != '\\')) ins = !ins;
                    if (ins) continue;
                    if (ch == '[') bd++;
                    else if (ch == ']' && --bd == 0) { arb = k; break; }
                }
                if (arb != std::string::npos && arb > alb) {
                    for (const auto &kv : split_top_level(rhs.substr(alb + 1, arb - alb - 1), ',')) {
                        size_t keq = kv.find('=');
                        if (keq != std::string::npos) {
                            std::string kname = trim(kv.substr(0, keq));
                            if (kname != "name" && kname != "shape") {
                                mc.args.emplace_back(kname, trim(kv.substr(keq + 1)));
                            }
                        }
                    }
                }
            }
        }

        /* Fold compile-time constexpr_* ops directly into proc.consts */
        if (op_name == "constexpr_affine_dequantize") {
            CpuTensor qt, st_t, zpt, axt;
            if (!resolve_c(get_call_arg(mc, "quantized_data"), qt) ||
                !resolve_c(get_call_arg(mc, "scale"), st_t)) {
                fail_reason = "cpu ref: constexpr_affine_dequantize missing const";
                return false;
            }
            const bool has_zp = resolve_c(get_call_arg(mc, "zero_point"), zpt);
            int64_t ax = 0;
            bool has_ax = false;
            if (resolve_c(get_call_arg(mc, "axis"), axt) && !axt.i64.empty()) {
                ax = axt.i64[0];
                if (ax < 0) ax += (int64_t)mc.out_shape.size();
                has_ax = true;
            }
            uint32_t nelm = tensor_elms(mc.out_shape);
            size_t rank = mc.out_shape.size();
            auto stride_o = compute_strides(mc.out_shape);
            auto sample_param = [&](const CpuTensor &pt, uint32_t idx) -> float {
                if (pt.f32.empty()) return 0.0f;
                if (pt.f32.size() == 1u) return pt.f32[0];
                if (pt.shape.size() == rank) {
                    size_t pidx = 0;
                    for (size_t k = 0; k < rank; ++k) {
                        uint32_t ck = (idx / stride_o[k]) % mc.out_shape[k];
                        uint32_t pk = (pt.shape[k] == 1u) ? 0u : ((ck * pt.shape[k]) / mc.out_shape[k]);
                        pidx = pidx * pt.shape[k] + pk;
                    }
                    return (pidx < pt.f32.size()) ? pt.f32[pidx] : 0.0f;
                }
                if (has_ax && ax >= 0 && (size_t)ax < rank) {
                    uint32_t c_ax = (idx / stride_o[(size_t)ax]) % mc.out_shape[(size_t)ax];
                    return (c_ax < pt.f32.size()) ? pt.f32[c_ax] : 0.0f;
                }
                return pt.f32[idx % pt.f32.size()];
            };
            CpuTensor om;
            om.dtype = "fp32";
            om.shape = mc.out_shape;
            om.is_const = true;
            om.f32.resize(nelm);
            for (uint32_t i = 0; i < nelm; ++i) {
                float qv = qt.at_f(i);
                float sc = sample_param(st_t, i);
                float zp = has_zp ? sample_param(zpt, i) : 0.0f;
                om.f32[i] = (qv - zp) * sc;
            }
            proc.consts[mc.out_name] = std::move(om);
            continue;
        }

        if (op_name == "constexpr_blockwise_shift_scale") {
            CpuTensor dt, sct, oft;
            if (!resolve_c(get_call_arg(mc, "data"), dt) ||
                !resolve_c(get_call_arg(mc, "scale"), sct)) {
                fail_reason = "cpu ref: constexpr_blockwise_shift_scale missing const";
                return false;
            }
            const bool has_off = resolve_c(get_call_arg(mc, "offset"), oft);
            uint32_t nelm = tensor_elms(mc.out_shape);
            size_t rank = mc.out_shape.size();
            auto stride_o = compute_strides(mc.out_shape);
            auto block_idx = [&](const CpuTensor &pt, uint32_t idx) -> size_t {
                if (pt.f32.size() <= 1u) return 0u;
                if (pt.shape.size() != rank) return idx % pt.f32.size();
                size_t pidx = 0;
                for (size_t k = 0; k < rank; ++k) {
                    uint32_t ck = (idx / stride_o[k]) % mc.out_shape[k];
                    uint32_t pk = (pt.shape[k] == 1u) ? 0u : ((ck * pt.shape[k]) / mc.out_shape[k]);
                    pidx = pidx * pt.shape[k] + pk;
                }
                return std::min(pidx, pt.f32.size() - 1u);
            };
            CpuTensor om;
            om.dtype = mc.out_dtype.empty() ? "fp32" : mc.out_dtype;
            om.shape = mc.out_shape;
            om.is_const = true;
            om.f32.resize(nelm);
            for (uint32_t i = 0; i < nelm; ++i) {
                float dv = dt.at_f(i);
                float sc = sct.f32[block_idx(sct, i)];
                float ov = has_off ? oft.f32[block_idx(oft, i)] : 0.0f;
                om.f32[i] = (dv - ov) * sc;
            }
            // Materialize a declared fp16 constant at its MIL precision before
            // widening for BNNS. Keep the convolution accumulation in float.
            if (om.dtype == "fp16") {
                for (float &value : om.f32) value = (float)(__fp16)value;
            }
            proc.consts[mc.out_name] = std::move(om);
            continue;
        }

        if (op_name == "constexpr_lut_to_dense") {
            CpuTensor it_t, lt;
            if (!resolve_c(get_call_arg(mc, "indices"), it_t) ||
                !resolve_c(get_call_arg(mc, "lut"), lt)) {
                fail_reason = "cpu ref: constexpr_lut_to_dense missing const";
                return false;
            }
            uint32_t nelm = tensor_elms(mc.out_shape);
            size_t rank = mc.out_shape.size();
            auto stride_o = compute_strides(mc.out_shape);
            CpuTensor om;
            om.dtype = "fp32";
            om.shape = mc.out_shape;
            om.is_const = true;
            om.f32.resize(nelm);
            if (lt.shape.size() >= rank + 2 && lt.shape[rank] > 0) {
                uint32_t n_cent = lt.shape[rank], vec_len = lt.shape[rank + 1] ? lt.shape[rank + 1] : 1u;
                for (uint32_t i = 0; i < nelm; ++i) {
                    size_t grp = 0;
                    for (size_t k = 0; k < rank; ++k) {
                        uint32_t ck = (i / stride_o[k]) % mc.out_shape[k];
                        uint32_t gk = (lt.shape[k] == 1u) ? 0u : ((ck * lt.shape[k]) / mc.out_shape[k]);
                        grp = grp * lt.shape[k] + gk;
                    }
                    int64_t ci_v = it_t.at_i(i);
                    if (ci_v < 0) ci_v = 0;
                    if ((uint32_t)ci_v >= n_cent) ci_v = (int64_t)n_cent - 1;
                    size_t lidx = (grp * n_cent + (size_t)ci_v) * vec_len;
                    om.f32[i] = (lidx < lt.f32.size()) ? lt.f32[lidx] : 0.0f;
                }
            } else {
                size_t klen = lt.f32.size();
                for (uint32_t i = 0; i < nelm; ++i) {
                    int64_t ci_v = it_t.at_i(i);
                    if (ci_v < 0) ci_v = 0;
                    if ((size_t)ci_v >= klen) ci_v = (int64_t)klen - 1;
                    om.f32[i] = klen ? lt.f32[(size_t)ci_v] : 0.0f;
                }
            }
            proc.consts[mc.out_name] = std::move(om);
            continue;
        }

        // Reject operations outside the run_cpu_mil_proc dispatch before a
        // caller advertises this procedure as a runnable reference.
        static const std::unordered_set<std::string> supported_ops = {
            "pixel_buffer_to_tensor", "shape", "cast", "identity", "tensor_buffer_to_tensor",
            "tensor_to_tensor_buffer", "squeeze", "expand_dims", "reshape", "transpose", "slice_by_index",
            "concat", "split", "tile", "pad", "gather", "conv", "linear", "matmul", "batch_matmul", "add",
            "sub", "mul", "real_div", "maximum", "minimum", "equal", "greater", "greater_equal", "less",
            "select", "relu", "relu6", "clamped_relu", "sigmoid", "tanh", "gelu", "silu", "swish", "exp",
            "sqrt", "rsqrt", "clip", "softmax", "layer_norm", "batch_norm", "max_pool", "avg_pool",
            "reduce_mean", "reduce_sum", "reduce_max", "reduce_argmax", "upsample_bilinear",
            "upsample_nearest_neighbor"
        };
        if (!supported_ops.count(mc.op_name)) {
            fail_reason = "cpu ref: unsupported MIL op " + mc.op_name;
            return false;
        }
        proc.calls.push_back(std::move(mc));
    }
    return !proc.calls.empty();
}

static inline void compute_conv_pad(uint32_t Hi, uint32_t Wi, uint32_t KH, uint32_t KW,
                                    uint32_t sh, uint32_t sw, uint32_t dh, uint32_t dw,
                                    const std::string &ptype, const std::vector<int64_t> &pad_vec,
                                    uint32_t &Ho, uint32_t &Wo,
                                    uint32_t &pt, uint32_t &pb, uint32_t &pl, uint32_t &pr) {
    uint32_t eff_kh = (KH - 1u) * dh + 1u;
    uint32_t eff_kw = (KW - 1u) * dw + 1u;
    pt = pb = pl = pr = 0u;
    if (ptype == "same") {
        Ho = (Hi + sh - 1u) / sh;
        Wo = (Wi + sw - 1u) / sw;
        uint32_t ph_tot = ((Ho - 1u) * sh + eff_kh > Hi) ? ((Ho - 1u) * sh + eff_kh - Hi) : 0u;
        uint32_t pw_tot = ((Wo - 1u) * sw + eff_kw > Wi) ? ((Wo - 1u) * sw + eff_kw - Wi) : 0u;
        pt = ph_tot / 2u;
        pb = ph_tot - pt;
        pl = pw_tot / 2u;
        pr = pw_tot - pl;
    } else {
        if (ptype == "custom" || !pad_vec.empty()) {
            if (pad_vec.size() == 2u) {
                pl = (uint32_t)pad_vec[0];
                pr = (uint32_t)pad_vec[1];
            } else if (pad_vec.size() >= 4u) {
                pt = (uint32_t)pad_vec[0];
                pb = (uint32_t)pad_vec[1];
                pl = (uint32_t)pad_vec[2];
                pr = (uint32_t)pad_vec[3];
            }
        }
        Ho = (Hi + pt + pb >= eff_kh) ? ((Hi + pt + pb - eff_kh) / sh + 1u) : 1u;
        Wo = (Wi + pl + pr >= eff_kw) ? ((Wi + pl + pr - eff_kw) / sw + 1u) : 1u;
    }
}

/* Accelerate's cblas_sgemm runs single-threaded on this machine (实测, M=192 N=836 K=1728:
 * 25 GFLOP/s serial vs 180-240 GFLOP/s split over the 12 Oryon cores with GCD). Split the
 * larger of M / N into column / row panels and run them with dispatch_apply. */
static inline size_t cpu_par_chunks(double work, double min_work_per_chunk, size_t max_by_dim) {
    static const size_t ncpu = [] { long n = sysconf(_SC_NPROCESSORS_ONLN); return (size_t)(n > 0 ? n : 1); }();
    size_t c = (size_t)(work / min_work_per_chunk);
    c = std::min(c, ncpu * 2u);
    c = std::min(c, max_by_dim);
    return std::max<size_t>(c, 1u);
}

template <typename F>
static inline void cpu_par_for(size_t n, size_t chunks, F &&fn) {
    if (chunks <= 1u || n <= 1u) { fn((size_t)0, n); return; }
    chunks = std::min(chunks, n);
    auto *fp = &fn; /* dispatch_apply is synchronous; call through a pointer, never copy the functor */
    dispatch_apply(chunks, DISPATCH_APPLY_AUTO, ^(size_t q) {
        const size_t b = n * q / chunks, e = n * (q + 1u) / chunks;
        if (b < e) (*fp)(b, e);
    });
}

static inline void par_sgemm(bool ta, bool tb, int M, int N, int K,
                             const float *A, int lda, const float *B, int ldb,
                             float *C, int ldc) {
    const CBLAS_TRANSPOSE TA = ta ? CblasTrans : CblasNoTrans;
    const CBLAS_TRANSPOSE TB = tb ? CblasTrans : CblasNoTrans;
    const double flops = 2.0 * (double)M * (double)N * (double)K;
    const bool splitN = N >= M;
    const size_t chunks = cpu_par_chunks(flops, 4.0e6, (size_t)std::max(1, (splitN ? N : M) / 16));
    if (chunks <= 1u) {
        cblas_sgemm(CblasRowMajor, TA, TB, M, N, K, 1.0f, A, lda, B, ldb, 0.0f, C, ldc);
        return;
    }
    const size_t dim = (size_t)(splitN ? N : M);
    dispatch_apply(chunks, DISPATCH_APPLY_AUTO, ^(size_t q) {
        const size_t b0 = dim * q / chunks, b1 = dim * (q + 1u) / chunks;
        if (b0 >= b1) return;
        if (splitN) {
            const float *Bq = tb ? B + b0 * (size_t)ldb : B + b0;
            cblas_sgemm(CblasRowMajor, TA, TB, M, (int)(b1 - b0), K, 1.0f, A, lda, Bq, ldb, 0.0f, C + b0, ldc);
        } else {
            const float *Aq = ta ? A + b0 : A + b0 * (size_t)lda;
            cblas_sgemm(CblasRowMajor, TA, TB, (int)(b1 - b0), N, K, 1.0f, Aq, lda, B, ldb, 0.0f,
                        C + b0 * (size_t)ldc, ldc);
        }
    });
}

static inline void exec_conv_im2col_sgemm(const float *x, uint32_t Nb, uint32_t Ci, uint32_t Hi, uint32_t Wi,
                                   const float *w, uint32_t Co, uint32_t KH, uint32_t KW,
                                   const float *bias,
                                   uint32_t sh, uint32_t sw, uint32_t pt, uint32_t pb, uint32_t pl, uint32_t pr,
                                   uint32_t dh, uint32_t dw, uint32_t groups,
                                   uint32_t Ho, uint32_t Wo, float *y,
                                   std::vector<float> *scratch_col = nullptr) {
    (void)pb;
    (void)pr;
    const uint32_t ci_g = Ci / groups;
    const uint32_t co_g = Co / groups;
    const size_t out_hw = (size_t)Ho * Wo;
    const size_t in_hw = (size_t)Hi * Wi;

    /* Fast path: depthwise 2D */
    if (groups == Ci && Ci == Co) {
        const size_t dw_chunks = cpu_par_chunks((double)Nb * Co * out_hw * KH * KW, 2.0e5, (size_t)Nb * Co);
        cpu_par_for((size_t)Nb * Co, dw_chunks, [&](size_t q0, size_t q1) {
        for (size_t q = q0; q < q1; ++q) {
            const uint32_t n = (uint32_t)(q / Co), c = (uint32_t)(q % Co);
            {
                const float *xp = x + ((size_t)n * Ci + c) * in_hw;
                const float *wp = w + (size_t)c * KH * KW;
                float *yp = y + ((size_t)n * Co + c) * out_hw;
                const float bv = bias ? bias[c] : 0.0f;
                for (uint32_t oh = 0u; oh < Ho; ++oh) {
                    for (uint32_t ow = 0u; ow < Wo; ++ow) {
                        float acc = bv;
                        for (uint32_t kh = 0u; kh < KH; ++kh) {
                            int32_t ih = (int32_t)(oh * sh + kh * dh) - (int32_t)pt;
                            if (ih < 0 || (uint32_t)ih >= Hi) continue;
                            for (uint32_t kw = 0u; kw < KW; ++kw) {
                                int32_t iw = (int32_t)(ow * sw + kw * dw) - (int32_t)pl;
                                if (iw < 0 || (uint32_t)iw >= Wi) continue;
                                acc += xp[(size_t)ih * Wi + (size_t)iw] * wp[(size_t)kh * KW + kw];
                            }
                        }
                        yp[(size_t)oh * Wo + ow] = acc;
                    }
                }
            }
        }
        });
        return;
    }

    const size_t K = (size_t)ci_g * KH * KW;
    const bool fast_1x1 = (KH == 1u && KW == 1u && sh == 1u && sw == 1u && pt == 0u && pl == 0u && Hi == Ho && Wi == Wo);

    auto fill_im2col_ic = [&](const float *xic, float *col_ic) {
        for (uint32_t kh = 0u; kh < KH; ++kh) {
            for (uint32_t kw = 0u; kw < KW; ++kw) {
                float *crow = col_ic + ((size_t)kh * KW + kw) * out_hw;
                const int32_t iw_off = (int32_t)(kw * dw) - (int32_t)pl;
                for (uint32_t oh = 0u; oh < Ho; ++oh) {
                    const int32_t ih = (int32_t)(oh * sh + kh * dh) - (int32_t)pt;
                    float *drow = crow + (size_t)oh * Wo;
                    if (ih < 0 || (uint32_t)ih >= Hi) {
                        memset(drow, 0, (size_t)Wo * sizeof(float));
                        continue;
                    }
                    const float *srow = xic + (size_t)ih * Wi;
                    if (sw == 1u) {
                        const int32_t ow0 = (iw_off < 0) ? -iw_off : 0;
                        const int32_t ow1 = ((int32_t)Wi - iw_off < (int32_t)Wo) ? ((int32_t)Wi - iw_off) : (int32_t)Wo;
                        if (ow0 >= ow1) {
                            memset(drow, 0, (size_t)Wo * sizeof(float));
                        } else {
                            if (ow0 > 0) memset(drow, 0, (size_t)ow0 * sizeof(float));
                            memcpy(drow + ow0, srow + (iw_off + ow0), (size_t)(ow1 - ow0) * sizeof(float));
                            if (ow1 < (int32_t)Wo) memset(drow + ow1, 0, (size_t)((int32_t)Wo - ow1) * sizeof(float));
                        }
                    } else if (sw == 2u) {
                        const int32_t ow0 = (iw_off < 0) ? ((-iw_off + 1) / 2) : 0;
                        const int32_t max_ow = ((int32_t)Wi - iw_off + 1) / 2;
                        const int32_t ow1 = (max_ow < (int32_t)Wo) ? max_ow : (int32_t)Wo;
                        if (ow0 >= ow1) {
                            memset(drow, 0, (size_t)Wo * sizeof(float));
                        } else {
                            if (ow0 > 0) memset(drow, 0, (size_t)ow0 * sizeof(float));
                            int32_t iw = iw_off + ow0 * 2;
                            for (int32_t ow = ow0; ow < ow1; ++ow, iw += 2) drow[ow] = srow[iw];
                            if (ow1 < (int32_t)Wo) memset(drow + ow1, 0, (size_t)((int32_t)Wo - ow1) * sizeof(float));
                        }
                    } else {
                        for (uint32_t ow = 0u; ow < Wo; ++ow) {
                            int32_t iw = iw_off + (int32_t)(ow * sw);
                            drow[ow] = (iw >= 0 && (uint32_t)iw < Wi) ? srow[(size_t)iw] : 0.0f;
                        }
                    }
                }
            }
        }
    };

    if (groups >= 2u) {
        const size_t g_chunks = cpu_par_chunks((double)Nb * groups * co_g * out_hw * K, 1.0e5, (size_t)Nb * groups);
        if (g_chunks > 1u) {
            cpu_par_for((size_t)Nb * groups, g_chunks, [&](size_t q0, size_t q1) {
                std::vector<float> col_local;
                if (!fast_1x1) col_local.resize(K * out_hw);
                for (size_t q = q0; q < q1; ++q) {
                    const uint32_t n = (uint32_t)(q / groups);
                    const uint32_t g = (uint32_t)(q % groups);
                    const float *xg = x + ((size_t)n * Ci + (size_t)g * ci_g) * in_hw;
                    const float *wg = w + (size_t)g * co_g * K;
                    float *yg = y + ((size_t)n * Co + (size_t)g * co_g) * out_hw;
                    const float *matB = xg;
                    if (!fast_1x1) {
                        for (uint32_t ic = 0u; ic < ci_g; ++ic) {
                            fill_im2col_ic(xg + (size_t)ic * in_hw, col_local.data() + (size_t)ic * KH * KW * out_hw);
                        }
                        matB = col_local.data();
                    }
                    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                                (int)co_g, (int)out_hw, (int)K, 1.0f, wg, (int)K, matB, (int)out_hw, 0.0f, yg, (int)out_hw);
                    if (bias) {
                        for (uint32_t oc = 0u; oc < co_g; ++oc) {
                            float bv = bias[g * co_g + oc];
                            if (bv != 0.0f) {
                                float *yo = yg + (size_t)oc * out_hw;
                                vDSP_vsadd(yo, 1, &bv, yo, 1, (vDSP_Length)out_hw);
                            }
                        }
                    }
                }
            });
            return;
        }
    }

    std::vector<float> col_fallback;
    std::vector<float> &col = scratch_col ? *scratch_col : col_fallback;
    if (!fast_1x1 && col.size() < K * out_hw) col.resize(K * out_hw);

    for (uint32_t n = 0u; n < Nb; ++n) {
        for (uint32_t g = 0u; g < groups; ++g) {
            const float *xg = x + ((size_t)n * Ci + (size_t)g * ci_g) * in_hw;
            const float *wg = w + (size_t)g * co_g * K;
            float *yg = y + ((size_t)n * Co + (size_t)g * co_g) * out_hw;

            const float *matB = xg;
            if (!fast_1x1) {
                const size_t ic_chunks = cpu_par_chunks((double)K * out_hw, 1.5e5, ci_g);
                float *colp = col.data();
                cpu_par_for(ci_g, ic_chunks, [&](size_t ic0, size_t ic1) {
                    for (uint32_t ic = (uint32_t)ic0; ic < (uint32_t)ic1; ++ic) {
                        fill_im2col_ic(xg + (size_t)ic * in_hw, colp + (size_t)ic * KH * KW * out_hw);
                    }
                });
                matB = colp;
            }

            par_sgemm(false, false, (int)co_g, (int)out_hw, (int)K, wg, (int)K, matB, (int)out_hw,
                      yg, (int)out_hw);

            if (bias) {
                for (uint32_t oc = 0u; oc < co_g; ++oc) {
                    float bv = bias[g * co_g + oc];
                    if (bv != 0.0f) {
                        float *yo = yg + (size_t)oc * out_hw;
                        vDSP_vsadd(yo, 1, &bv, yo, 1, (vDSP_Length)out_hw);
                    }
                }
            }
        }
    }
}

} // namespace cpu_detail

inline void CpuProcAst::BnnsConvCache::clear() {
    std::lock_guard<std::mutex> lk(mu);
    for (auto &kv : filters) {
        if (kv.second) BNNSFilterDestroy(kv.second);
    }
    filters.clear();
    free_f32_pool.clear();
    free_f32_pool.shrink_to_fit();
    conv_col_scratch.clear();
    conv_col_scratch.shrink_to_fit();
    cpu_detail::BnnsMemPool::inst().purge();
}
inline void CpuProcAst::clear_bnns_cache() const {
    if (bnns_cache) bnns_cache->clear();
}

static inline std::vector<ParsedMilFunc> read_mil_functions(NSURL *url, std::string &file,
                                                            bool &is_e5_ane_mil, std::string &failure) {
    if (!url || !url.path) {
        failure = "cpu ref: nil modelURL";
        return {};
    }
    NSString *p = url.path;
    NSString *base = p;
    /* aned persists a model as the *directory* "<cid>.mil/" (model.mil + weights); only strip
     * the last component when the path really is a .mil file. */
    BOOL pIsDir = NO;
    const BOOL pExists = [[NSFileManager defaultManager] fileExistsAtPath:p isDirectory:&pIsDir];
    if ([p hasSuffix:@".mil"] && !(pExists && pIsDir)) base = [p stringByDeletingLastPathComponent];

    NSArray<NSString *> *cands = @[
        p,
        [base stringByAppendingPathComponent:@"model.mil"],
        [base stringByAppendingPathComponent:@"main.mil"]
    ];
    NSString *milText = nil;
    for (NSString *cand in cands) {
        BOOL isDir = NO;
        if ([[NSFileManager defaultManager] fileExistsAtPath:cand isDirectory:&isDir] && !isDir &&
            [cand hasSuffix:@".mil"]) {
            milText = [NSString stringWithContentsOfFile:cand encoding:NSUTF8StringEncoding error:nil];
            if (milText) {
                file = cand.UTF8String;
                break;
            }
        }
    }
    if (!milText) {
        failure = "cpu ref: no .mil file found";
        return {};
    }

    std::string raw = [milText UTF8String];
    std::string clean;
    clean.reserve(raw.size());
    bool in_str = false;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (c == '"' && (i == 0 || raw[i - 1] != '\\')) in_str = !in_str;
        if (!in_str && c == '/' && i + 1 < raw.size() && raw[i + 1] == '/') {
            while (i < raw.size() && raw[i] != '\n') i++;
            clean.push_back('\n');
            continue;
        }
        clean.push_back(c);
    }

    auto funcs = parse_mil_functions(clean);
    if (funcs.empty()) {
        failure = "cpu ref: no func main";
        return {};
    }
    const std::string url_cstr = [p UTF8String] ? [p UTF8String] : "";
    is_e5_ane_mil = (url_cstr.find("ane_mil_model") != std::string::npos) ||
                          (clean.find("func main_ane") != std::string::npos);
    return funcs;
}

struct MilJob {
    size_t fidx;
    std::string name;
    std::vector<std::string> aliases;
    ShapeDict fmap;
};

static inline std::vector<MilJob> mil_jobs(const std::vector<ParsedMilFunc> &funcs, const std::string &url_cstr) {
    std::vector<MilJob> jobs;
    if (funcs.size() > 1u) {
        for (size_t fi = 0; fi < funcs.size(); ++fi) {
            ShapeDict ds;
            std::vector<std::pair<std::string, ShapeDict>> es;
            parse_flexible_shapes(funcs[fi].func_attrs, ds, es);
            MilJob j{fi, funcs[fi].name, {}, std::move(ds)};
            if (fi == 0u && j.name != "main" && j.name != "main_ane") j.aliases = {"main", "main_ane"};
            jobs.push_back(std::move(j));
        }
    } else {
        ShapeDict ds;
        std::vector<std::pair<std::string, ShapeDict>> es;
        parse_flexible_shapes(funcs[0].func_attrs, ds, es);
        if (es.size() > 1u) {
            for (size_t ei = 0; ei < es.size(); ++ei) {
                MilJob j{0u, "main_ane_" + es[ei].first, {"main_" + es[ei].first, es[ei].first}, es[ei].second};
                if (es[ei].second == ds || (ds.empty() && ei == 0u)) {
                    j.aliases.push_back("main");
                    j.aliases.push_back("main_ane");
                }
                jobs.push_back(std::move(j));
            }
        } else {
            MilJob j{0u, funcs[0].name, {}, std::move(ds)};
            std::string sk;
            size_t mk = url_cstr.rfind("/main_");
            if (mk != std::string::npos) {
                size_t ks = mk + 6u;
                size_t ke = url_cstr.find('/', ks);
                if (ke == std::string::npos) ke = url_cstr.size();
                if (ke > ks) {
                    std::string cand = url_cstr.substr(ks, ke - ks);
                    if (cand != "ane") sk = cand;
                }
            }
            if (!sk.empty()) {
                for (const auto &kv : es) if (kv.first == sk) { j.fmap = kv.second; break; }
            }
            if (j.fmap.empty() && !es.empty()) j.fmap = es[0].second;
            jobs.push_back(std::move(j));
        }
    }

    return jobs;
}

static inline std::shared_ptr<CpuMilProgram> compile_cpu_mil_from_url(
        NSURL *url, const std::string *only_proc_name = nullptr, int32_t only_proc_idx = -1,
        bool defer_extra_procs = false) {
    auto prog = std::make_shared<CpuMilProgram>();
    std::string file;
    auto funcs = read_mil_functions(url, file, prog->is_e5_ane_mil, prog->fail_reason);
    if (funcs.empty()) return prog;
    prog->base_path = file.substr(0, file.rfind('/'));
    auto jobs = mil_jobs(funcs, url.path.UTF8String);
    const bool selective = (only_proc_idx >= 0) || (only_proc_name && !only_proc_name->empty());
    bool any_loaded = false;
    for (size_t ji = 0; ji < jobs.size(); ++ji) {
        const auto &jb = jobs[ji];
        CpuProcAst ast;
        ast.name = jb.name;
        ast.aliases = jb.aliases;
        bool want = !selective;
        if (!want && only_proc_idx >= 0 && ji == static_cast<size_t>(only_proc_idx)) want = true;
        if (!want && only_proc_name && !only_proc_name->empty()) {
            if (jb.name == *only_proc_name) want = true;
            else {
                for (const auto &al : jb.aliases) {
                    if (al == *only_proc_name) { want = true; break; }
                }
            }
        }
        if (want) {
            std::string err;
            if (!cpu_detail::build_cpu_proc_ast(funcs[jb.fidx], jb.fmap, prog->base_path, ast, err)) {
                prog->fail_reason = err;
                return prog;
            }
            ast.loaded = true;
            // Validate every procedure, keeping only one set of expanded FP32
            // weights resident until the other shapes are actually requested.
            if (defer_extra_procs && ji > 0u) ast.release_resources(true);
            any_loaded = true;
        }
        prog->procs.push_back(std::move(ast));
    }
    prog->valid = !prog->procs.empty() && (!selective || any_loaded);
    return prog;
}

static inline bool ensure_cpu_mil_proc_loaded(NSURL *url,
                                              std::shared_ptr<CpuMilProgram> &prog,
                                              uint32_t target_idx,
                                              const std::string *target_name = nullptr) {
    if (prog && prog->valid && target_idx < prog->procs.size() && prog->procs[target_idx].loaded) {
        return true;
    }
    if (!url) return false;
    auto single = compile_cpu_mil_from_url(url, target_name, static_cast<int32_t>(target_idx));
    if (!single || !single->valid) return false;
    if (!prog || !prog->valid || prog->procs.size() != single->procs.size()) {
        prog = single;
        return target_idx < prog->procs.size() && prog->procs[target_idx].loaded;
    }
    if (target_idx < single->procs.size() && single->procs[target_idx].loaded) {
        prog->procs[target_idx] = std::move(single->procs[target_idx]);
        return true;
    }
    if (target_name && !target_name->empty()) {
        for (size_t i = 0; i < single->procs.size(); ++i) {
            if (single->procs[i].loaded) {
                prog->procs[i] = std::move(single->procs[i]);
                return i == target_idx;
            }
        }
    }
    return false;
}

static inline bool run_cpu_mil_proc(const CpuProcAst &proc,
                                    const std::vector<CpuTensor> &inputs,
                                    std::vector<CpuTensor> &outputs,
                                    std::string *err_out = nullptr,
                                    const CpuLayerTraceFn &trace_fn = nullptr,
                                    size_t stop_after_op = SIZE_MAX) {
    if (inputs.size() != proc.inputs.size()) {
        if (err_out) *err_out = "cpu ref: input count mismatch";
        return false;
    }
    static const bool kProf = [] { const char *e = getenv("X1E_CPUREF_PROF"); return e && atoi(e) > 0; }();
    using prof_clock = std::chrono::steady_clock;
    const auto prof_t0 = prof_clock::now();
    std::unordered_map<std::string, std::pair<double, uint32_t>> prof_ops;
    std::unordered_map<std::string, CpuTensor> env;
    for (size_t i = 0; i < inputs.size(); ++i) {
        env[proc.inputs[i].name] = inputs[i];
    }
    const double prof_env_ms = kProf ? std::chrono::duration<double, std::milli>(prof_clock::now() - prof_t0).count() : 0.0;

    auto get_t = [&](const std::string &nm) -> const CpuTensor * {
        auto it = env.find(nm);
        if (it != env.end()) return &it->second;
        auto cit = proc.consts.find(nm);
        return (cit != proc.consts.end()) ? &cit->second : nullptr;
    };

    const size_t n_ops = std::min(proc.calls.size(), stop_after_op);
    std::unordered_map<std::string, size_t> last_use;
    last_use.reserve(n_ops * 2u);
    auto mark_tokens = [&](const std::string &s, size_t idx) {
        size_t i = 0, len = s.size();
        while (i < len) {
            unsigned char ch = (unsigned char)s[i];
            if (isalnum(ch) || ch == '_') {
                size_t j = i + 1;
                while (j < len && (isalnum((unsigned char)s[j]) || s[j] == '_')) ++j;
                last_use[s.substr(i, j - i)] = idx;
                i = j;
            } else {
                ++i;
            }
        }
    };
    for (size_t ci = 0; ci < n_ops; ++ci) {
        for (const auto &kv : proc.calls[ci].args) mark_tokens(kv.second, ci);
    }
    for (const auto &rn : proc.return_names) last_use[rn] = n_ops;

    std::vector<std::vector<float>> free_f32;
    std::vector<float> conv_col_scratch;
    if (proc.bnns_cache) {
        std::lock_guard<std::mutex> lk(proc.bnns_cache->mu);
        free_f32.swap(proc.bnns_cache->free_f32_pool);
        conv_col_scratch.swap(proc.bnns_cache->conv_col_scratch);
    }
    struct ScratchReturnGuard {
        std::shared_ptr<CpuProcAst::BnnsConvCache> cache;
        std::vector<std::vector<float>> &pool;
        std::vector<float> &col;
        ~ScratchReturnGuard() {
            if (!cache) return;
            std::lock_guard<std::mutex> lk(cache->mu);
            for (auto &v : pool) {
                if (cache->free_f32_pool.size() >= 64u) break;
                if (v.capacity() >= 1024u && v.capacity() <= (16u << 20)) {
                    cache->free_f32_pool.push_back(std::move(v));
                }
            }
            if (col.capacity() <= (16u << 20) && col.capacity() > cache->conv_col_scratch.capacity()) {
                cache->conv_col_scratch = std::move(col);
            }
        }
    } scratch_guard{proc.bnns_cache, free_f32, conv_col_scratch};
    auto alloc_f32 = [&](std::vector<float> &v, size_t need) {
        size_t best_idx = SIZE_MAX;
        size_t best_cap = SIZE_MAX;
        for (size_t k = 0; k < free_f32.size(); ++k) {
            size_t cap = free_f32[k].capacity();
            if (cap >= need && cap <= std::max<size_t>(need * 2u, 4096u) && cap < best_cap) {
                best_cap = cap;
                best_idx = k;
            }
        }
        if (best_idx != SIZE_MAX) {
            v = std::move(free_f32[best_idx]);
            free_f32[best_idx] = std::move(free_f32.back());
            free_f32.pop_back();
            v.resize(need);
        } else {
            v.resize(need);
        }
    };
    auto recycle_dead_inputs = [&](size_t ci) {
        if (stop_after_op < proc.calls.size()) return;
        for (const auto &kv : proc.calls[ci].args) {
            const std::string &s = kv.second;
            size_t i = 0, len = s.size();
            while (i < len) {
                unsigned char ch = (unsigned char)s[i];
                if (isalnum(ch) || ch == '_') {
                    size_t j = i + 1;
                    while (j < len && (isalnum((unsigned char)s[j]) || s[j] == '_')) ++j;
                    std::string tok = s.substr(i, j - i);
                    auto lit = last_use.find(tok);
                    if (lit != last_use.end() && lit->second == ci) {
                        auto eit = env.find(tok);
                        if (eit != env.end()) {
                            if (eit->second.f32.capacity() >= 1024u) free_f32.push_back(std::move(eit->second.f32));
                            env.erase(eit);
                        }
                    }
                    i = j;
                } else {
                    ++i;
                }
            }
        }
    };
    for (size_t ci = 0; ci < n_ops; ++ci) {
        const MilCall &c = proc.calls[ci];
        const std::string &op = c.op_name;
        auto arg = [&](const char *k) -> std::string { return cpu_detail::get_call_arg(c, k); };
        const auto prof_op_t0 = kProf ? prof_clock::now() : prof_clock::time_point{};
        std::string prof_key;

        CpuTensor out;
        out.dtype = c.out_dtype.empty() ? "fp32" : c.out_dtype;
        out.shape = c.out_shape;

        if (op == "pixel_buffer_to_tensor") {
            const CpuTensor *x = get_t(arg("input").empty() ? arg("x") : arg("input"));
            if (!x) { if (err_out) *err_out = "cpu ref: pixel_buffer_to_tensor missing input"; return false; }
            out = *x;
            if (x->shape.size() == 2u) {
                /* Already unpacked as [4, H, W] into x->f32; enforce [4, H, W] */
                out.shape = {4u, x->shape[0], x->shape[1]};
            }
            out.dtype = "fp32";
        } else if (op == "shape") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: shape missing x"; return false; }
            out.dtype = "int32";
            out.shape = {(uint32_t)x->shape.size()};
            out.i64.resize(x->shape.size());
            out.f32.resize(x->shape.size());
            for (size_t k = 0; k < x->shape.size(); ++k) {
                out.i64[k] = (int64_t)x->shape[k];
                out.f32[k] = (float)x->shape[k];
            }
        } else if (op == "cast" || op == "identity" ||
                   op == "tensor_buffer_to_tensor" || op == "tensor_to_tensor_buffer") {
            std::string xn = arg("x");
            if (xn.empty()) xn = arg("input");
            const CpuTensor *x = get_t(xn);
            if (!x) { if (err_out) *err_out = "cpu ref: " + op + " missing x/input"; return false; }
            out = *x;
            if (!c.out_dtype.empty()) out.dtype = c.out_dtype;
            if (!cpu_detail::has_zero_dim(c.out_shape) && !c.out_shape.empty()) out.shape = c.out_shape;
            if (op == "tensor_to_tensor_buffer" && !c.out_strides.empty()) {
                out.strides = c.out_strides;
            } else if (op == "tensor_buffer_to_tensor") {
                out.strides.clear();
            }
        } else if (op == "squeeze") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: squeeze missing x"; return false; }
            out = *x;
            const CpuTensor *ax_t = get_t(arg("axes"));
            if (!cpu_detail::has_zero_dim(c.out_shape) && !c.out_shape.empty()) {
                out.shape = c.out_shape;
            } else if (ax_t && !ax_t->i64.empty()) {
                std::vector<uint32_t> nsh;
                for (size_t k = 0; k < x->shape.size(); ++k) {
                    bool rm = false;
                    for (int64_t a : ax_t->i64) {
                        int64_t aa = (a < 0) ? (a + (int64_t)x->shape.size()) : a;
                        if (aa == (int64_t)k) rm = true;
                    }
                    if (!rm) nsh.push_back(x->shape[k]);
                }
                out.shape = std::move(nsh);
            } else {
                std::vector<uint32_t> nsh;
                for (uint32_t d : x->shape) if (d != 1u) nsh.push_back(d);
                out.shape = std::move(nsh);
            }
        } else if (op == "expand_dims") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *ax_t = get_t(arg("axes"));
            if (!x) { if (err_out) *err_out = "cpu ref: expand_dims missing x"; return false; }
            out = *x;
            if (!cpu_detail::has_zero_dim(c.out_shape) && !c.out_shape.empty()) {
                out.shape = c.out_shape;
            } else if (ax_t) {
                size_t nr = x->shape.size() + ax_t->i64.size();
                std::vector<uint32_t> nsh(nr, 0u);
                for (int64_t a : ax_t->i64) {
                    int64_t aa = (a < 0) ? (a + (int64_t)nr) : a;
                    if (aa >= 0 && (size_t)aa < nr) nsh[(size_t)aa] = 1u;
                }
                size_t xi = 0;
                for (size_t k = 0; k < nr; ++k) {
                    if (nsh[k] == 0u && xi < x->shape.size()) nsh[k] = x->shape[xi++];
                }
                out.shape = std::move(nsh);
            }
        } else if (op == "reshape") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *sh_t = get_t(arg("shape"));
            if (!x || !sh_t) { if (err_out) *err_out = "cpu ref: reshape missing args"; return false; }
            out = *x;
            size_t tot = x->elms();
            std::vector<uint32_t> nsh;
            int neg_i = -1;
            size_t known = 1u;
            for (size_t k = 0; k < sh_t->i64.size(); ++k) {
                int64_t dv = sh_t->i64[k];
                if (dv < 0) { neg_i = (int)k; nsh.push_back(1u); }
                else if (dv == 0 && k < x->shape.size()) { nsh.push_back(x->shape[k]); known *= x->shape[k]; }
                else { nsh.push_back((uint32_t)dv); known *= (size_t)dv; }
            }
            if (neg_i >= 0 && known > 0) nsh[(size_t)neg_i] = (uint32_t)(tot / known);
            out.shape = std::move(nsh);
        } else if (op == "transpose") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *pm_t = get_t(arg("perm"));
            if (!x || !pm_t) { if (err_out) *err_out = "cpu ref: transpose missing args"; return false; }
            size_t rank = x->shape.size();
            std::vector<uint32_t> nsh(rank);
            for (size_t k = 0; k < rank; ++k) nsh[k] = x->shape[(size_t)pm_t->i64[k]];
            out.shape = nsh;
            size_t tot = x->elms();
            out.f32.resize(tot);
            if (!x->i64.empty()) out.i64.resize(tot);
            auto st_in = cpu_detail::compute_strides(x->shape);
            auto st_out = cpu_detail::compute_strides(nsh);
            std::vector<size_t> inv_stride(rank);
            for (size_t k = 0; k < rank; ++k) inv_stride[k] = st_in[(size_t)pm_t->i64[k]];
            for (size_t oi = 0; oi < tot; ++oi) {
                size_t rem = oi, si = 0;
                for (size_t k = 0; k < rank; ++k) {
                    size_t coord = rem / st_out[k];
                    rem %= st_out[k];
                    si += coord * inv_stride[k];
                }
                out.f32[oi] = x->at_f(si);
                if (!out.i64.empty()) out.i64[oi] = x->at_i(si);
            }
        } else if (op == "slice_by_index") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *bg = get_t(arg("begin"));
            const CpuTensor *ed = get_t(arg("end"));
            if (!x || !bg || !ed) { if (err_out) *err_out = "cpu ref: slice_by_index missing args"; return false; }
            const CpuTensor *st_t = get_t(arg("stride"));
            const CpuTensor *bm_t = get_t(arg("begin_mask"));
            const CpuTensor *em_t = get_t(arg("end_mask"));
            const CpuTensor *sm_t = get_t(arg("squeeze_mask"));
            size_t rank = x->shape.size();
            std::vector<int64_t> b(rank, 0), e(rank, 0), s(rank, 1);
            std::vector<uint32_t> nsh, full_sh;
            for (size_t k = 0; k < rank; ++k) {
                int64_t dim = (int64_t)x->shape[k];
                int64_t sv = (st_t && k < st_t->i64.size() && st_t->i64[k] != 0) ? st_t->i64[k] : 1;
                bool bmask = (bm_t && k < bm_t->i64.size() && bm_t->i64[k] != 0);
                bool emask = (em_t && k < em_t->i64.size() && em_t->i64[k] != 0);
                bool sqmask = (sm_t && k < sm_t->i64.size() && sm_t->i64[k] != 0);
                if (sqmask) {
                    int64_t idx = (k < bg->i64.size()) ? bg->at_i(k) : 0;
                    if (idx < 0) idx += dim;
                    idx = std::max<int64_t>(0, std::min<int64_t>(dim - 1, idx));
                    b[k] = idx; e[k] = idx + 1; s[k] = 1;
                    full_sh.push_back(1u);
                } else {
                    int64_t bv = bmask ? (sv > 0 ? 0 : dim - 1) : (k < bg->i64.size() ? bg->at_i(k) : 0);
                    int64_t ev = emask ? (sv > 0 ? dim : -1) : (k < ed->i64.size() ? ed->at_i(k) : dim);
                    if (!bmask && bv < 0) bv += dim;
                    if (!emask && ev < 0) ev += dim;
                    if (sv > 0) {
                        bv = std::max<int64_t>(0, std::min<int64_t>(dim, bv));
                        ev = std::max<int64_t>(0, std::min<int64_t>(dim, ev));
                        uint32_t dlen = (ev > bv) ? (uint32_t)((ev - bv + sv - 1) / sv) : 0u;
                        b[k] = bv; e[k] = ev; s[k] = sv;
                        full_sh.push_back(dlen);
                        nsh.push_back(dlen);
                    } else {
                        bv = std::max<int64_t>(0, std::min<int64_t>(dim - 1, bv));
                        ev = std::max<int64_t>(-1, std::min<int64_t>(dim - 1, ev));
                        uint32_t dlen = (bv > ev) ? (uint32_t)((bv - ev + (-sv) - 1) / (-sv)) : 0u;
                        b[k] = bv; e[k] = ev; s[k] = sv;
                        full_sh.push_back(dlen);
                        nsh.push_back(dlen);
                    }
                }
            }
            out.shape = nsh.empty() ? std::vector<uint32_t>{} : nsh;
            size_t tot = 1u;
            for (uint32_t d : full_sh) tot *= d;
            out.f32.resize(tot);
            if (!x->i64.empty()) out.i64.resize(tot);
            auto st_in = cpu_detail::compute_strides(x->shape);
            auto st_out = cpu_detail::compute_strides(full_sh);
            for (size_t oi = 0; oi < tot; ++oi) {
                size_t rem = oi, si = 0;
                for (size_t k = 0; k < rank; ++k) {
                    size_t coord = rem / st_out[k];
                    rem %= st_out[k];
                    int64_t icoord = b[k] + (int64_t)coord * s[k];
                    si += (size_t)icoord * st_in[k];
                }
                out.f32[oi] = x->at_f(si);
                if (!out.i64.empty()) out.i64[oi] = x->at_i(si);
            }
        } else if (op == "concat") {
            std::string vs = arg("values");
            if (vs.size() >= 2 && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
            auto parts = split_top_level(vs, ',');
            const CpuTensor *ax_t = get_t(arg("axis"));
            int64_t ax = (ax_t && !ax_t->i64.empty()) ? ax_t->i64[0] : 0;
            std::vector<const CpuTensor *> pvec;
            for (const auto &pn : parts) {
                const CpuTensor *pt = get_t(pn);
                if (!pt) { if (err_out) *err_out = "cpu ref: concat missing input " + pn; return false; }
                pvec.push_back(pt);
            }
            bool all_scalar = true;
            for (auto *pt : pvec) if (!pt->shape.empty()) { all_scalar = false; break; }
            if (all_scalar || pvec[0]->shape.size() <= 1u) {
                for (auto *pt : pvec) {
                    size_t n = pt->elms();
                    for (size_t i = 0; i < n; ++i) {
                        out.f32.push_back(pt->at_f(i));
                        out.i64.push_back(pt->at_i(i));
                    }
                }
                out.shape = {(uint32_t)out.f32.size()};
            } else {
                std::vector<uint32_t> nsh = pvec[0]->shape;
                if (ax < 0) ax += (int64_t)nsh.size();
                uint32_t sum_ax = 0u;
                for (auto *pt : pvec) sum_ax += pt->shape[(size_t)ax];
                nsh[(size_t)ax] = sum_ax;
                out.shape = nsh;
                uint32_t outer = 1u, inner = 1u;
                for (int64_t k = 0; k < ax; ++k) outer *= nsh[(size_t)k];
                for (size_t k = (size_t)ax + 1; k < nsh.size(); ++k) inner *= nsh[k];
                size_t tot = (size_t)outer * sum_ax * inner;
                alloc_f32(out.f32, tot);
                bool has_i = !pvec[0]->i64.empty();
                if (has_i) out.i64.resize(tot);
                uint32_t c_off = 0u;
                for (auto *pt : pvec) {
                    uint32_t ck = pt->shape[(size_t)ax];
                    const bool fast_f32 = (!has_i && pt->f32.size() >= (size_t)outer * ck * inner);
                    const size_t blk = (size_t)ck * inner;
                    if (fast_f32) {
                        const float *sp = pt->f32.data();
                        float *dp = out.f32.data();
                        for (uint32_t o = 0u; o < outer; ++o) {
                            memcpy(dp + (size_t)(o * sum_ax + c_off) * inner, sp + (size_t)o * blk, blk * sizeof(float));
                        }
                    } else {
                        for (uint32_t o = 0u; o < outer; ++o) {
                            for (uint32_t x = 0u; x < blk; ++x) {
                                size_t si = (size_t)o * blk + x;
                                size_t di = (size_t)(o * sum_ax + c_off) * inner + x;
                                out.f32[di] = pt->at_f(si);
                                if (has_i) out.i64[di] = pt->at_i(si);
                            }
                        }
                    }
                    c_off += ck;
                }
            }
        } else if (op == "split") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *ax_t = get_t(arg("axis"));
            const CpuTensor *ss_t = get_t(arg("split_sizes"));
            const CpuTensor *ns_t = get_t(arg("num_splits"));
            if (!x) { if (err_out) *err_out = "cpu ref: split missing x"; return false; }
            int64_t ax = (ax_t && !ax_t->i64.empty()) ? ax_t->i64[0] : 0;
            if (ax < 0) ax += (int64_t)x->shape.size();
            std::vector<uint32_t> sizes;
            if (ss_t && !ss_t->i64.empty()) {
                for (int64_t v : ss_t->i64) sizes.push_back((uint32_t)v);
            } else if (ns_t && !ns_t->i64.empty()) {
                uint32_t nsp = (uint32_t)ns_t->i64[0];
                uint32_t per = x->shape[(size_t)ax] / nsp;
                sizes.assign(nsp, per);
            }
            uint32_t outer = 1u, inner = 1u;
            for (int64_t k = 0; k < ax; ++k) outer *= x->shape[(size_t)k];
            for (size_t k = (size_t)ax + 1; k < x->shape.size(); ++k) inner *= x->shape[k];
            uint32_t ax_dim = x->shape[(size_t)ax];
            uint32_t off = 0u;
            for (size_t si_idx = 0; si_idx < sizes.size(); ++si_idx) {
                CpuTensor part;
                part.dtype = x->dtype;
                part.shape = x->shape;
                part.shape[(size_t)ax] = sizes[si_idx];
                size_t ptot = (size_t)outer * sizes[si_idx] * inner;
                part.f32.resize(ptot);
                for (uint32_t o = 0u; o < outer; ++o) {
                    memcpy(part.f32.data() + (size_t)o * sizes[si_idx] * inner,
                           x->f32.data() + ((size_t)o * ax_dim + off) * inner,
                           (size_t)sizes[si_idx] * inner * sizeof(float));
                }
                off += sizes[si_idx];
                std::string oname = (si_idx == 0u) ? c.out_name : c.extra_outs[si_idx - 1u].name;
                if (trace_fn) trace_fn(ci, op, oname, part.shape, part.f32.data(), part.f32.size());
                env[oname] = std::move(part);
            }
            continue;
        } else if (op == "tile") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *rp_t = get_t(arg("reps"));
            if (!x || !rp_t) { if (err_out) *err_out = "cpu ref: tile missing args"; return false; }
            size_t rank = x->shape.size();
            std::vector<uint32_t> nsh(rank);
            for (size_t k = 0; k < rank; ++k) nsh[k] = x->shape[k] * (uint32_t)rp_t->i64[k];
            out.shape = nsh;
            size_t tot = 1u;
            for (uint32_t d : nsh) tot *= d;
            out.f32.resize(tot);
            auto st_in = cpu_detail::compute_strides(x->shape);
            auto st_out = cpu_detail::compute_strides(nsh);
            for (size_t oi = 0; oi < tot; ++oi) {
                size_t rem = oi, si = 0;
                for (size_t k = 0; k < rank; ++k) {
                    size_t coord = (rem / st_out[k]) % x->shape[k];
                    rem %= st_out[k];
                    si += coord * st_in[k];
                }
                out.f32[oi] = x->at_f(si);
            }
        } else if (op == "pad") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *p_t = get_t(arg("pad"));
            const CpuTensor *cv_t = get_t(arg("constant_val"));
            if (!x || !p_t) { if (err_out) *err_out = "cpu ref: pad missing args"; return false; }
            float cval = cv_t ? cv_t->at_f(0) : 0.0f;
            size_t rank = x->shape.size();
            std::vector<uint32_t> nsh(rank), pb(rank, 0u);
            for (size_t k = 0; k < rank; ++k) {
                uint32_t b = (2 * k < p_t->i64.size()) ? (uint32_t)p_t->i64[2 * k] : 0u;
                uint32_t a = (2 * k + 1 < p_t->i64.size()) ? (uint32_t)p_t->i64[2 * k + 1] : 0u;
                pb[k] = b;
                nsh[k] = x->shape[k] + b + a;
            }
            out.shape = nsh;
            size_t tot = 1u;
            for (uint32_t d : nsh) tot *= d;
            out.f32.assign(tot, cval);
            auto st_in = cpu_detail::compute_strides(x->shape);
            auto st_out = cpu_detail::compute_strides(nsh);
            size_t itot = x->elms();
            for (size_t ii = 0; ii < itot; ++ii) {
                size_t rem = ii, oi = 0;
                for (size_t k = 0; k < rank; ++k) {
                    size_t coord = rem / st_in[k];
                    rem %= st_in[k];
                    oi += (coord + pb[k]) * st_out[k];
                }
                out.f32[oi] = x->at_f(ii);
            }
        } else if (op == "gather") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *ind = get_t(arg("indices"));
            if (!x || !ind) { if (err_out) *err_out = "cpu ref: gather missing args"; return false; }
            const CpuTensor *ax_t = get_t(arg("axis"));
            const CpuTensor *bd_t = get_t(arg("batch_dims"));
            int64_t ax = (ax_t && !ax_t->i64.empty()) ? ax_t->i64[0] : 0;
            if (ax < 0) ax += (int64_t)x->shape.size();
            int64_t bd = (bd_t && !bd_t->i64.empty()) ? bd_t->i64[0] : 0;
            uint32_t batch = 1u, outer = 1u, axis_dim = x->shape[(size_t)ax], inner = 1u;
            for (int64_t k = 0; k < bd; ++k) batch *= x->shape[(size_t)k];
            for (int64_t k = bd; k < ax; ++k) outer *= x->shape[(size_t)k];
            for (size_t k = (size_t)ax + 1; k < x->shape.size(); ++k) inner *= x->shape[k];
            uint32_t K = (uint32_t)(ind->elms() / std::max<uint32_t>(1u, batch));
            std::vector<uint32_t> nsh;
            for (int64_t k = 0; k < ax; ++k) nsh.push_back(x->shape[(size_t)k]);
            for (size_t k = (size_t)bd; k < ind->shape.size(); ++k) nsh.push_back(ind->shape[k]);
            for (size_t k = (size_t)ax + 1; k < x->shape.size(); ++k) nsh.push_back(x->shape[k]);
            out.shape = std::move(nsh);
            out.f32.resize((size_t)batch * outer * K * inner);
            bool has_i = !x->i64.empty();
            if (has_i) out.i64.resize(out.f32.size());
            size_t di = 0;
            for (uint32_t b = 0u; b < batch; ++b) {
                for (uint32_t o = 0u; o < outer; ++o) {
                    for (uint32_t k = 0u; k < K; ++k) {
                        int64_t iv = ind->at_i((size_t)b * K + k);
                        if (iv < 0) iv += axis_dim;
                        iv = std::max<int64_t>(0, std::min<int64_t>((int64_t)axis_dim - 1, iv));
                        size_t sb = ((size_t)(b * outer + o) * axis_dim + (size_t)iv) * inner;
                        for (uint32_t i = 0u; i < inner; ++i) {
                            out.f32[di] = x->at_f(sb + i);
                            if (has_i) out.i64[di] = x->at_i(sb + i);
                            di++;
                        }
                    }
                }
            }
        } else if (op == "conv") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *w = get_t(arg("weight"));
            const CpuTensor *b = get_t(arg("bias"));
            if (!x || !w) { if (err_out) *err_out = "cpu ref: conv missing x/weight"; return false; }
            bool is_1d = (w->shape.size() == 3u);
            auto xd4 = (is_1d && x->shape.size() == 3u)
                           ? std::array<uint32_t, 4>{x->shape[0], x->shape[1], 1u, x->shape[2]}
                           : normalize_dims4(x->shape);
            uint32_t Nb = xd4[0], Ci = xd4[1], Hi = xd4[2], Wi = xd4[3];
            uint32_t Co = w->shape[0];
            uint32_t KH = is_1d ? 1u : w->shape[2], KW = is_1d ? w->shape[2] : w->shape[3];
            uint32_t sh = 1u, sw = 1u, dh = 1u, dw = 1u, groups = 1u;
            if (const CpuTensor *st_t = get_t(arg("strides"))) {
                if (st_t->i64.size() == 1u) sw = (uint32_t)st_t->i64[0];
                else if (st_t->i64.size() >= 2u) { sh = (uint32_t)st_t->i64[0]; sw = (uint32_t)st_t->i64[1]; }
            }
            if (const CpuTensor *dl_t = get_t(arg("dilations"))) {
                if (dl_t->i64.size() == 1u) dw = (uint32_t)dl_t->i64[0];
                else if (dl_t->i64.size() >= 2u) { dh = (uint32_t)dl_t->i64[0]; dw = (uint32_t)dl_t->i64[1]; }
            }
            if (const CpuTensor *gr_t = get_t(arg("groups"))) {
                if (!gr_t->i64.empty()) groups = std::max<uint32_t>(1u, (uint32_t)gr_t->i64[0]);
            }
            const CpuTensor *pt_t = get_t(arg("pad_type"));
            const CpuTensor *pd_t = get_t(arg("pad"));
            std::string ptype = pt_t ? pt_t->str_val : "valid";
            std::vector<int64_t> pvec = pd_t ? pd_t->i64 : std::vector<int64_t>{};
            uint32_t Ho = 1u, Wo = 1u, pt = 0u, pb = 0u, pl = 0u, pr = 0u;
            cpu_detail::compute_conv_pad(Hi, Wi, KH, KW, sh, sw, dh, dw, ptype, pvec, Ho, Wo, pt, pb, pl, pr);
            out.shape = is_1d ? std::vector<uint32_t>{Nb, Co, Wo} : std::vector<uint32_t>{Nb, Co, Ho, Wo};
            alloc_f32(out.f32, (size_t)Nb * Co * Ho * Wo);
            bool fuse_relu = false;
            if (!is_1d && stop_after_op >= proc.calls.size() && !trace_fn && ci + 1u < n_ops &&
                proc.calls[ci + 1u].op_name == "relu" &&
                cpu_detail::get_call_arg(proc.calls[ci + 1u], "x") == c.out_name) {
                auto lit = last_use.find(c.out_name);
                if (lit != last_use.end() && lit->second == ci + 1u) fuse_relu = true;
            }
            if (kProf) {
                char kb[96];
                snprintf(kb, sizeof(kb), "conv[%u>%u k%ux%u s%u g%u %ux%u]", Ci, Co, KH, KW, sw, groups, Ho, Wo);
                prof_key = kb;
            }
            BNNSFilter bflt = nullptr;
            const bool can_bnns = (w->is_const && x->f32.size() >= (size_t)Nb * Ci * Hi * Wi);
            if (can_bnns) {
                uint64_t fkey = ((uint64_t)ci << 40) ^ ((uint64_t)Hi << 28) ^ ((uint64_t)Wi << 16) ^
                                ((uint64_t)Ho << 8) ^ ((uint64_t)Wo << 1) ^ (fuse_relu ? 1ULL : 0ULL);
                if (!proc.bnns_cache) proc.bnns_cache = std::make_shared<CpuProcAst::BnnsConvCache>();
                std::lock_guard<std::mutex> lk(proc.bnns_cache->mu);
                auto fit = proc.bnns_cache->filters.find(fkey);
                if (fit != proc.bnns_cache->filters.end()) {
                    bflt = fit->second;
                } else {
                    BNNSLayerParametersConvolution lp = {};
                    lp.i_desc.layout = BNNSDataLayoutImageCHW;
                    lp.i_desc.size[0] = Wi; lp.i_desc.size[1] = Hi; lp.i_desc.size[2] = Ci;
                    lp.i_desc.data_type = BNNSDataTypeFloat32;
                    lp.o_desc.layout = BNNSDataLayoutImageCHW;
                    lp.o_desc.size[0] = Wo; lp.o_desc.size[1] = Ho; lp.o_desc.size[2] = Co;
                    lp.o_desc.data_type = BNNSDataTypeFloat32;
                    lp.w_desc.layout = BNNSDataLayoutConvolutionWeightsOIHW;
                    lp.w_desc.size[0] = KW; lp.w_desc.size[1] = KH; lp.w_desc.size[2] = Ci / groups; lp.w_desc.size[3] = Co;
                    lp.w_desc.data_type = BNNSDataTypeFloat32;
                    lp.w_desc.data = (void *)w->f32.data();
                    if (b && !b->f32.empty()) {
                        lp.bias.layout = BNNSDataLayoutVector;
                        lp.bias.size[0] = Co;
                        lp.bias.data_type = BNNSDataTypeFloat32;
                        lp.bias.data = (void *)b->f32.data();
                    }
                    lp.activation.function = fuse_relu ? BNNSActivationFunctionRectifiedLinear : BNNSActivationFunctionIdentity;
                    lp.x_stride = sw; lp.y_stride = sh;
                    lp.x_dilation_stride = dw; lp.y_dilation_stride = dh;
                    lp.groups = groups;
                    lp.pad[0] = pl; lp.pad[1] = pr; lp.pad[2] = pt; lp.pad[3] = pb;
                    BNNSFilterParameters fp = {};
                    fp.alloc_memory = cpu_detail::bnns_pool_alloc_cb;
                    fp.free_memory = cpu_detail::bnns_pool_free_cb;
                    bflt = BNNSFilterCreateLayerConvolution(&lp, &fp);
                    proc.bnns_cache->filters[fkey] = bflt;
                }
            }
            if (bflt) {
                if (Nb == 1u) {
                    BNNSFilterApply(bflt, x->f32.data(), out.f32.data());
                } else {
                    BNNSFilterApplyBatch(bflt, Nb, x->f32.data(), (size_t)Ci * Hi * Wi,
                                         out.f32.data(), (size_t)Co * Ho * Wo);
                }
                if (fuse_relu) {
                    const std::string &relu_out = proc.calls[ci + 1u].out_name;
                    out.dtype = proc.calls[ci + 1u].out_dtype.empty() ? "fp32" : proc.calls[ci + 1u].out_dtype;
                    env[relu_out] = std::move(out);
                    recycle_dead_inputs(ci);
                    if (kProf) {
                        auto &pe = prof_ops[prof_key];
                        pe.first += std::chrono::duration<double, std::milli>(prof_clock::now() - prof_op_t0).count();
                        pe.second += 1u;
                    }
                    ++ci;
                    continue;
                }
            } else {
                fuse_relu = false;
                cpu_detail::exec_conv_im2col_sgemm(x->f32.data(), Nb, Ci, Hi, Wi,
                                                   w->f32.data(), Co, KH, KW,
                                                   b ? b->f32.data() : nullptr,
                                                   sh, sw, pt, pb, pl, pr, dh, dw, groups,
                                                   Ho, Wo, out.f32.data(), &conv_col_scratch);
            }
        } else if (op == "linear") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *w = get_t(arg("weight"));
            const CpuTensor *b = get_t(arg("bias"));
            if (!x || !w) { if (err_out) *err_out = "cpu ref: linear missing args"; return false; }
            uint32_t N = w->shape[0], K = w->shape[1];
            uint32_t M = (uint32_t)(x->elms() / K);
            out.shape = x->shape;
            out.shape.back() = N;
            out.f32.resize((size_t)M * N);
            cpu_detail::par_sgemm(false, true, (int)M, (int)N, (int)K, x->f32.data(), (int)K,
                                  w->f32.data(), (int)K, out.f32.data(), (int)N);
            if (b) {
                for (uint32_t m = 0u; m < M; ++m) {
                    vDSP_vadd(out.f32.data() + (size_t)m * N, 1, b->f32.data(), 1,
                              out.f32.data() + (size_t)m * N, 1, (vDSP_Length)N);
                }
            }
        } else if (op == "einsum") {
            /* Product of two tensors over named axes (adapted from Surface-X2). */
            std::string vs = arg("values");
            if (vs.size() >= 2 && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
            const auto parts = split_top_level(vs, ',');
            const CpuTensor *a = parts.size() == 2 ? get_t(parts[0]) : nullptr, *b = parts.size() == 2 ? get_t(parts[1]) : nullptr, *eq_t = get_t(arg("equation"));
            std::string eq = eq_t ? eq_t->str_val : "";
            eq.erase(std::remove_if(eq.begin(), eq.end(), ::isspace), eq.end());
            const size_t comma = eq.find(','), arrow = eq.find("->");
            if (!a || !b || comma == std::string::npos || arrow == std::string::npos || comma > arrow) { if (err_out) *err_out = "cpu ref: einsum args"; return false; }
            const std::string la = eq.substr(0, comma), lb = eq.substr(comma + 1, arrow - comma - 1), lo = eq.substr(arrow + 2);
            if (la.size() != a->shape.size() || lb.size() != b->shape.size()) { if (err_out) *err_out = "cpu ref: einsum rank"; return false; }
            std::unordered_map<char, size_t> dim;
            for (size_t k = 0; k < la.size(); ++k) dim[la[k]] = a->shape[k];
            for (size_t k = 0; k < lb.size(); ++k) dim[lb[k]] = b->shape[k];
            std::string bc, mc, nc, kc;
            for (char ch : lo) {
                const bool ia = la.find(ch) != std::string::npos, ib = lb.find(ch) != std::string::npos;
                if (!ia && !ib) { if (err_out) *err_out = "cpu ref: einsum axis"; return false; }
                (ia && ib ? bc : ia ? mc : nc).push_back(ch);
            }
            for (char ch : la) if (lo.find(ch) == std::string::npos) kc.push_back(ch);
            for (char ch : lb) if (lo.find(ch) == std::string::npos && kc.find(ch) == std::string::npos) { if (err_out) *err_out = "cpu ref: einsum sum"; return false; }
            auto size_of = [&](const std::string &l) { size_t n = 1; for (char ch : l) n *= dim[ch]; return n; };
            auto turned = [&](const std::function<float(size_t)> &x, const std::string &from, const std::string &to) {
                std::vector<size_t> step(to.size()), at(to.size(), 0);
                for (size_t k = 0; k < to.size(); ++k) { step[k] = 1; for (size_t j = from.find(to[k]) + 1; j < from.size(); ++j) step[k] *= dim[from[j]]; }
                std::vector<float> y(size_of(to));
                size_t si = 0;
                for (size_t i = 0; i < y.size(); ++i) {
                    y[i] = x(si);
                    for (size_t k = to.size(); k-- > 0;) { si += step[k]; if (++at[k] < dim[to[k]]) break; si -= step[k] * at[k]; at[k] = 0; }
                }
                return y;
            };
            const size_t Bn = size_of(bc), Mn = size_of(mc), Nn = size_of(nc), Kn = size_of(kc);
            const auto A = turned([&](size_t i) { return a->at_f(i); }, la, bc + mc + kc), Q = turned([&](size_t i) { return b->at_f(i); }, lb, bc + kc + nc);
            std::vector<float> C(Bn * Mn * Nn);
            for (size_t i = 0; i < Bn; ++i) cpu_detail::par_sgemm(false, false, (int)Mn, (int)Nn, (int)Kn, A.data() + i * Mn * Kn, (int)Kn, Q.data() + i * Kn * Nn, (int)Nn, C.data() + i * Mn * Nn, (int)Nn);
            out.shape.clear();
            for (char ch : lo) out.shape.push_back((uint32_t)dim[ch]);
            out.f32 = turned([&](size_t i) { return C[i]; }, bc + mc + nc, lo);
        } else if (op == "matmul" || op == "batch_matmul") {
            const CpuTensor *a = get_t(arg("x"));
            const CpuTensor *b = get_t(arg("y"));
            if (!a || !b) { if (err_out) *err_out = "cpu ref: matmul missing args"; return false; }
            const CpuTensor *tx_t = get_t(arg("transpose_x"));
            const CpuTensor *ty_t = get_t(arg("transpose_y"));
            bool tx = (tx_t && !tx_t->i64.empty() && tx_t->i64[0] != 0);
            bool ty = (ty_t && !ty_t->i64.empty() && ty_t->i64[0] != 0);
            size_t ra = a->shape.size(), rb = b->shape.size();
            uint32_t a0 = a->shape[ra - 2], a1 = a->shape[ra - 1];
            uint32_t b0 = b->shape[rb - 2], b1 = b->shape[rb - 1];
            uint32_t M = tx ? a1 : a0, K = tx ? a0 : a1, N = ty ? b0 : b1;
            std::vector<uint32_t> ba(a->shape.begin(), a->shape.end() - 2);
            std::vector<uint32_t> bb(b->shape.begin(), b->shape.end() - 2);
            std::vector<uint32_t> bo = cpu_detail::broadcast_shape(ba, bb);
            auto sta = cpu_detail::compute_strides(ba), stb = cpu_detail::compute_strides(bb), sto = cpu_detail::compute_strides(bo);
            out.shape = bo;
            out.shape.push_back(M);
            out.shape.push_back(N);
            size_t batches = 1u;
            for (uint32_t d : bo) batches *= d;
            out.f32.resize(batches * M * N);
            size_t a_mat_sz = (size_t)a0 * a1, b_mat_sz = (size_t)b0 * b1, o_mat_sz = (size_t)M * N;
            for (size_t bi = 0; bi < batches; ++bi) {
                size_t ai = ba.empty() ? 0u : cpu_detail::broadcast_src_idx(bi, bo, sto, ba, sta);
                size_t bbi = bb.empty() ? 0u : cpu_detail::broadcast_src_idx(bi, bo, sto, bb, stb);
                cpu_detail::par_sgemm(tx, ty, (int)M, (int)N, (int)K,
                                      a->f32.data() + ai * a_mat_sz, (int)(tx ? M : K),
                                      b->f32.data() + bbi * b_mat_sz, (int)(ty ? K : N),
                                      out.f32.data() + bi * o_mat_sz, (int)N);
            }
        } else if (op == "add" || op == "sub" || op == "mul" || op == "real_div" ||
                   op == "maximum" || op == "minimum" || op == "equal" ||
                   op == "greater" || op == "greater_equal" || op == "less") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *y = get_t(arg("y"));
            if (!x || !y) { if (err_out) *err_out = "cpu ref: binary missing args"; return false; }
            out.shape = cpu_detail::broadcast_shape(x->shape, y->shape);
            size_t tot = 1u;
            for (uint32_t d : out.shape) tot *= d;
            alloc_f32(out.f32, tot);
            bool is_cmp = (op == "equal" || op == "greater" || op == "greater_equal" || op == "less");
            if (is_cmp) { out.dtype = "bool"; out.i64.resize(tot); }
            auto sx = cpu_detail::compute_strides(x->shape);
            auto sy = cpu_detail::compute_strides(y->shape);
            auto so = cpu_detail::compute_strides(out.shape);
            const bool same_shape = (x->shape == out.shape && y->shape == out.shape);
            if (same_shape && op == "add") {
                vDSP_vadd(x->f32.data(), 1, y->f32.data(), 1, out.f32.data(), 1, (vDSP_Length)tot);
            } else if (same_shape && op == "mul") {
                vDSP_vmul(x->f32.data(), 1, y->f32.data(), 1, out.f32.data(), 1, (vDSP_Length)tot);
            } else {
                /* Resolve the op once and walk the output in contiguous rows: the longest
                 * trailing block in which each operand is either fully present or fully
                 * broadcast becomes the inner loop (stride 1 or 0), so the broadcast index is
                 * computed once per row instead of once per element. Same arithmetic as before. */
                enum { B_ADD, B_SUB, B_MUL, B_DIV, B_MAX, B_MIN, B_EQ, B_GT, B_GE, B_LT } bk;
                if (op == "add") bk = B_ADD; else if (op == "sub") bk = B_SUB;
                else if (op == "mul") bk = B_MUL; else if (op == "real_div") bk = B_DIV;
                else if (op == "maximum") bk = B_MAX; else if (op == "minimum") bk = B_MIN;
                else if (op == "equal") bk = B_EQ; else if (op == "greater") bk = B_GT;
                else if (op == "greater_equal") bk = B_GE; else bk = B_LT;
                auto dense = [](const CpuTensor *t, std::vector<float> &tmp) -> const float * {
                    const size_t n = t->elms();
                    if (t->f32.size() >= n) return t->f32.data();
                    tmp.resize(n);
                    for (size_t i = 0; i < n; ++i) tmp[i] = t->at_f(i);
                    return tmp.data();
                };
                std::vector<float> xtmp, ytmp;
                const float *xd = dense(x, xtmp), *yd = dense(y, ytmp);
                const size_t R = out.shape.size();
                auto padded = [&](const std::vector<uint32_t> &sh) {
                    std::vector<uint32_t> r(R, 1u);
                    for (size_t k = 0; k < sh.size() && k < R; ++k) r[R - sh.size() + k] = sh[k];
                    return r;
                };
                const auto xp = padded(x->shape), yp = padded(y->shape);
                size_t inner = 1u, k = R;
                int xmode = -1, ymode = -1; /* 1 = present, 0 = broadcast */
                while (k > 0) {
                    const uint32_t od = out.shape[k - 1u];
                    if (od == 1u) { --k; continue; }
                    const int xm = (xp[k - 1u] == od) ? 1 : 0, ym = (yp[k - 1u] == od) ? 1 : 0;
                    if ((xmode >= 0 && xm != xmode) || (ymode >= 0 && ym != ymode)) break;
                    xmode = xm; ymode = ym;
                    inner *= od;
                    --k;
                }
                const size_t xs_in = (xmode == 1) ? 1u : 0u, ys_in = (ymode == 1) ? 1u : 0u;
                const size_t rows = (inner > 0u) ? tot / inner : 0u;
                float *od = out.f32.data();
                int64_t *oi = is_cmp ? out.i64.data() : nullptr;
                cpu_detail::cpu_par_for(rows, cpu_detail::cpu_par_chunks((double)tot, 1.0e5, rows), [&](size_t r0, size_t r1) {
                    for (size_t r = r0; r < r1; ++r) {
                        const size_t o0 = r * inner;
                        const size_t ix0 = same_shape ? o0 : cpu_detail::broadcast_src_idx(o0, out.shape, so, x->shape, sx);
                        const size_t iy0 = same_shape ? o0 : cpu_detail::broadcast_src_idx(o0, out.shape, so, y->shape, sy);
                        const float *a = xd + ix0, *b = yd + iy0;
                        float *o = od + o0;
                        switch (bk) {
                        case B_ADD: for (size_t i = 0; i < inner; ++i) o[i] = a[i * xs_in] + b[i * ys_in]; break;
                        case B_SUB: for (size_t i = 0; i < inner; ++i) o[i] = a[i * xs_in] - b[i * ys_in]; break;
                        case B_MUL: for (size_t i = 0; i < inner; ++i) o[i] = a[i * xs_in] * b[i * ys_in]; break;
                        case B_DIV: for (size_t i = 0; i < inner; ++i) o[i] = a[i * xs_in] / b[i * ys_in]; break;
                        case B_MAX: for (size_t i = 0; i < inner; ++i) { float u = a[i * xs_in], w = b[i * ys_in]; o[i] = (u > w) ? u : w; } break;
                        case B_MIN: for (size_t i = 0; i < inner; ++i) { float u = a[i * xs_in], w = b[i * ys_in]; o[i] = (u < w) ? u : w; } break;
                        case B_EQ: for (size_t i = 0; i < inner; ++i) o[i] = (a[i * xs_in] == b[i * ys_in]) ? 1.0f : 0.0f; break;
                        case B_GT: for (size_t i = 0; i < inner; ++i) o[i] = (a[i * xs_in] > b[i * ys_in]) ? 1.0f : 0.0f; break;
                        case B_GE: for (size_t i = 0; i < inner; ++i) o[i] = (a[i * xs_in] >= b[i * ys_in]) ? 1.0f : 0.0f; break;
                        case B_LT: for (size_t i = 0; i < inner; ++i) o[i] = (a[i * xs_in] < b[i * ys_in]) ? 1.0f : 0.0f; break;
                        }
                        if (oi) for (size_t i = 0; i < inner; ++i) oi[o0 + i] = (o[i] != 0.0f) ? 1 : 0;
                    }
                });
            }
        } else if (op == "select") {
            const CpuTensor *cond = get_t(arg("cond"));
            const CpuTensor *a = get_t(arg("a"));
            const CpuTensor *b = get_t(arg("b"));
            if (!cond || !a || !b) { if (err_out) *err_out = "cpu ref: select missing args"; return false; }
            out.shape = cpu_detail::broadcast_shape(cond->shape, cpu_detail::broadcast_shape(a->shape, b->shape));
            size_t tot = 1u;
            for (uint32_t d : out.shape) tot *= d;
            out.f32.resize(tot);
            auto sc = cpu_detail::compute_strides(cond->shape);
            auto sa = cpu_detail::compute_strides(a->shape);
            auto sb = cpu_detail::compute_strides(b->shape);
            auto so = cpu_detail::compute_strides(out.shape);
            for (size_t i = 0; i < tot; ++i) {
                size_t ic = cpu_detail::broadcast_src_idx(i, out.shape, so, cond->shape, sc);
                size_t ia = cpu_detail::broadcast_src_idx(i, out.shape, so, a->shape, sa);
                size_t ib = cpu_detail::broadcast_src_idx(i, out.shape, so, b->shape, sb);
                out.f32[i] = (cond->at_f(ic) != 0.0f) ? a->at_f(ia) : b->at_f(ib);
            }
        } else if (op == "relu" || op == "relu6" || op == "clamped_relu" || op == "sigmoid" ||
                   op == "tanh" || op == "gelu" || op == "silu" || op == "swish" ||
                   op == "exp" || op == "sqrt" || op == "rsqrt" || op == "clip" || op == "square") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: unary missing x"; return false; }
            out.shape = x->shape;
            size_t tot = x->elms();
            alloc_f32(out.f32, tot);
            float cmin = 0.0f, cmax = 6.0f;
            if (op == "clip") {
                const CpuTensor *at = get_t(arg("alpha"));
                const CpuTensor *bt = get_t(arg("beta"));
                cmin = at ? at->at_f(0) : -std::numeric_limits<float>::infinity();
                cmax = bt ? bt->at_f(0) : std::numeric_limits<float>::infinity();
            }
            const CpuTensor *mode_t = get_t(arg("mode"));
            bool gelu_tanh = (mode_t && mode_t->str_val == "TANH_APPROXIMATION");
            /* Resolve the op once (it used to be string-compared per element) and run the
             * element loop in parallel panels; results are bit-identical to the scalar loop. */
            enum { U_RELU, U_RELU6, U_CLIP, U_SIGMOID, U_TANH, U_EXP, U_SQRT, U_RSQRT, U_SILU, U_GELU_TANH, U_GELU, U_GELU_SIGMOID, U_SQUARE } uk;
            if (op == "relu") uk = U_RELU;
            else if (op == "relu6" || op == "clamped_relu") uk = U_RELU6;
            else if (op == "clip") uk = U_CLIP;
            else if (op == "sigmoid") uk = U_SIGMOID;
            else if (op == "tanh") uk = U_TANH;
            else if (op == "exp") uk = U_EXP;
            else if (op == "sqrt") uk = U_SQRT;
            else if (op == "rsqrt") uk = U_RSQRT;
            else if (op == "silu" || op == "swish") uk = U_SILU;
            else if (op == "square") uk = U_SQUARE;
            else if (mode_t && mode_t->str_val == "SIGMOID_APPROXIMATION") uk = U_GELU_SIGMOID;
            else uk = gelu_tanh ? U_GELU_TANH : U_GELU;
            std::vector<float> xconv;
            const float *xs = x->f32.data();
            if (x->f32.size() < tot) {
                xconv.resize(tot);
                for (size_t i = 0; i < tot; ++i) xconv[i] = x->at_f(i);
                xs = xconv.data();
            }
            float *ys = out.f32.data();
            const double ucost = (uk == U_RELU || uk == U_RELU6 || uk == U_CLIP) ? 1.0 : 20.0;
            cpu_detail::cpu_par_for(tot, cpu_detail::cpu_par_chunks((double)tot * ucost, 2.0e5, tot / 4096u + 1u),
                                    [&](size_t b, size_t e) {
                switch (uk) {
                case U_RELU:  for (size_t i = b; i < e; ++i) ys[i] = (xs[i] > 0.0f) ? xs[i] : 0.0f; break;
                case U_RELU6: for (size_t i = b; i < e; ++i) ys[i] = std::min(6.0f, std::max(0.0f, xs[i])); break;
                case U_CLIP:  for (size_t i = b; i < e; ++i) ys[i] = std::min(cmax, std::max(cmin, xs[i])); break;
                case U_SIGMOID: for (size_t i = b; i < e; ++i) ys[i] = 1.0f / (1.0f + expf(-xs[i])); break;
                case U_TANH:  for (size_t i = b; i < e; ++i) ys[i] = tanhf(xs[i]); break;
                case U_EXP:   for (size_t i = b; i < e; ++i) ys[i] = expf(xs[i]); break;
                case U_SQRT:  for (size_t i = b; i < e; ++i) ys[i] = sqrtf(std::max(0.0f, xs[i])); break;
                case U_RSQRT: for (size_t i = b; i < e; ++i) ys[i] = 1.0f / sqrtf(std::max(1e-12f, xs[i])); break;
                case U_SILU:  for (size_t i = b; i < e; ++i) ys[i] = xs[i] / (1.0f + expf(-xs[i])); break;
                case U_SQUARE: for (size_t i = b; i < e; ++i) ys[i] = xs[i] * xs[i]; break;
                case U_GELU_SIGMOID: for (size_t i = b; i < e; ++i) ys[i] = xs[i] / (1.0f + expf(-1.702f * xs[i])); break;
                case U_GELU_TANH:
                    for (size_t i = b; i < e; ++i) {
                        const float v = xs[i];
                        const float inner = 0.7978845608f * (v + 0.044715f * v * v * v);
                        ys[i] = 0.5f * v * (1.0f + tanhf(inner));
                    }
                    break;
                case U_GELU:
                    for (size_t i = b; i < e; ++i) ys[i] = 0.5f * xs[i] * (1.0f + erff(xs[i] * 0.70710678118f));
                    break;
                }
            });
        } else if (op == "softmax") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: softmax missing x"; return false; }
            const CpuTensor *ax_t = get_t(arg("axis"));
            int64_t ax = (ax_t && !ax_t->i64.empty()) ? ax_t->i64[0] : -1;
            if (ax < 0) ax += (int64_t)x->shape.size();
            out.shape = x->shape;
            out.f32.resize(x->elms());
            uint32_t outer = 1u, dim = x->shape[(size_t)ax], inner = 1u;
            for (int64_t k = 0; k < ax; ++k) outer *= x->shape[(size_t)k];
            for (size_t k = (size_t)ax + 1; k < x->shape.size(); ++k) inner *= x->shape[k];
            for (uint32_t o = 0u; o < outer; ++o) {
                for (uint32_t in = 0u; in < inner; ++in) {
                    float mx = -std::numeric_limits<float>::infinity();
                    for (uint32_t d = 0u; d < dim; ++d) {
                        mx = std::max(mx, x->f32[((size_t)o * dim + d) * inner + in]);
                    }
                    float sum = 0.0f;
                    for (uint32_t d = 0u; d < dim; ++d) {
                        float ev = expf(x->f32[((size_t)o * dim + d) * inner + in] - mx);
                        out.f32[((size_t)o * dim + d) * inner + in] = ev;
                        sum += ev;
                    }
                    float inv = (sum > 0.0f) ? (1.0f / sum) : 0.0f;
                    for (uint32_t d = 0u; d < dim; ++d) {
                        out.f32[((size_t)o * dim + d) * inner + in] *= inv;
                    }
                }
            }
        } else if (op == "layer_norm") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *ax_t = get_t(arg("axes"));
            const CpuTensor *gm = get_t(arg("gamma"));
            const CpuTensor *bt = get_t(arg("beta"));
            const CpuTensor *ep_t = get_t(arg("epsilon"));
            if (!x) { if (err_out) *err_out = "cpu ref: layer_norm missing x"; return false; }
            float eps = ep_t ? ep_t->at_f(0) : 1e-5f;
            size_t rank = x->shape.size();
            std::vector<uint8_t> is_norm(rank, 0u);
            if (ax_t && !ax_t->i64.empty()) {
                for (int64_t a : ax_t->i64) {
                    int64_t aa = (a < 0) ? (a + (int64_t)rank) : a;
                    if (aa >= 0 && (size_t)aa < rank) is_norm[(size_t)aa] = 1u;
                }
            } else if (rank > 0) {
                is_norm[rank - 1u] = 1u;
            }
            /* Fast contiguous tail normalization when trailing axes are normalized */
            size_t norm_start = rank;
            while (norm_start > 0 && is_norm[norm_start - 1u]) norm_start--;
            bool tail_contig = true;
            for (size_t k = 0; k < norm_start; ++k) if (is_norm[k]) tail_contig = false;
            out.shape = x->shape;
            size_t tot = x->elms();
            alloc_f32(out.f32, tot);
            if (tail_contig) {
                size_t norm_elms = 1u;
                for (size_t k = norm_start; k < rank; ++k) norm_elms *= x->shape[k];
                size_t outer = tot / std::max<size_t>(1u, norm_elms);
                for (size_t o = 0; o < outer; ++o) {
                    const float *xp = x->f32.data() + o * norm_elms;
                    float *yp = out.f32.data() + o * norm_elms;
                    double mean = 0.0;
                    for (size_t i = 0; i < norm_elms; ++i) mean += xp[i];
                    mean /= (double)norm_elms;
                    double var = 0.0;
                    for (size_t i = 0; i < norm_elms; ++i) {
                        double d = (double)xp[i] - mean;
                        var += d * d;
                    }
                    var /= (double)norm_elms;
                    float inv = (float)(1.0 / sqrt(var + (double)eps));
                    for (size_t i = 0; i < norm_elms; ++i) {
                        float v = (xp[i] - (float)mean) * inv;
                        if (gm) v *= gm->at_f(i % gm->elms());
                        if (bt) v += bt->at_f(i % bt->elms());
                        yp[i] = v;
                    }
                }
            } else {
                /* General axis normalization */
                std::vector<uint32_t> outer_sh(rank, 1u);
                for (size_t k = 0; k < rank; ++k) outer_sh[k] = is_norm[k] ? 1u : x->shape[k];
                auto st = cpu_detail::compute_strides(x->shape);
                size_t norm_cnt = 1u;
                for (size_t k = 0; k < rank; ++k) if (is_norm[k]) norm_cnt *= x->shape[k];
                size_t n_groups = tot / std::max<size_t>(1u, norm_cnt);
                std::unordered_map<size_t, std::pair<float, float>> stats;
                for (size_t i = 0; i < tot; ++i) {
                    size_t gid = 0u;
                    for (size_t k = 0; k < rank; ++k) {
                        if (!is_norm[k]) {
                            size_t c_k = (i / st[k]) % x->shape[k];
                            gid = gid * outer_sh[k] + c_k;
                        }
                    }
                    stats[gid].first += x->f32[i];
                }
                for (auto &kv : stats) kv.second.first /= (float)norm_cnt;
                for (size_t i = 0; i < tot; ++i) {
                    size_t gid = 0u;
                    for (size_t k = 0; k < rank; ++k) {
                        if (!is_norm[k]) {
                            size_t c_k = (i / st[k]) % x->shape[k];
                            gid = gid * outer_sh[k] + c_k;
                        }
                    }
                    float d = x->f32[i] - stats[gid].first;
                    stats[gid].second += d * d;
                }
                for (auto &kv : stats) kv.second.second = 1.0f / sqrtf(kv.second.second / (float)norm_cnt + eps);
                (void)n_groups;
                for (size_t i = 0; i < tot; ++i) {
                    size_t gid = 0u;
                    for (size_t k = 0; k < rank; ++k) {
                        if (!is_norm[k]) {
                            size_t c_k = (i / st[k]) % x->shape[k];
                            gid = gid * outer_sh[k] + c_k;
                        }
                    }
                    auto [m, inv] = stats[gid];
                    float v = (x->f32[i] - m) * inv;
                    if (gm) v *= gm->at_f(i % gm->elms());
                    if (bt) v += bt->at_f(i % bt->elms());
                    out.f32[i] = v;
                }
            }
        } else if (op == "batch_norm") {
            const CpuTensor *x = get_t(arg("x"));
            const CpuTensor *mn = get_t(arg("mean"));
            const CpuTensor *vr = get_t(arg("variance"));
            const CpuTensor *gm = get_t(arg("gamma"));
            const CpuTensor *bt = get_t(arg("beta"));
            const CpuTensor *ep_t = get_t(arg("epsilon"));
            if (!x || !mn || !vr) { if (err_out) *err_out = "cpu ref: batch_norm missing args"; return false; }
            float eps = ep_t ? ep_t->at_f(0) : 1e-5f;
            out.shape = x->shape;
            out.f32.resize(x->elms());
            auto xd4 = normalize_dims4(x->shape);
            uint32_t Nb = xd4[0], C = xd4[1], HW = xd4[2] * xd4[3];
            for (uint32_t n = 0u; n < Nb; ++n) {
                for (uint32_t c_i = 0u; c_i < C; ++c_i) {
                    float scale = 1.0f / sqrtf(vr->at_f(c_i) + eps);
                    if (gm) scale *= gm->at_f(c_i);
                    float bias = (bt ? bt->at_f(c_i) : 0.0f) - mn->at_f(c_i) * scale;
                    const float *xp = x->f32.data() + ((size_t)n * C + c_i) * HW;
                    float *yp = out.f32.data() + ((size_t)n * C + c_i) * HW;
                    for (uint32_t p = 0u; p < HW; ++p) yp[p] = xp[p] * scale + bias;
                }
            }
        } else if (op == "max_pool" || op == "avg_pool") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: pool missing x"; return false; }
            bool is_1d = (x->shape.size() == 3u);
            auto xd4 = is_1d ? std::array<uint32_t, 4>{x->shape[0], x->shape[1], 1u, x->shape[2]}
                             : normalize_dims4(x->shape);
            uint32_t Nb = xd4[0], C = xd4[1], Hi = xd4[2], Wi = xd4[3];
            uint32_t kh = 1u, kw = 1u, sh = 1u, sw = 1u;
            if (const CpuTensor *kv = get_t(arg("kernel_sizes"))) {
                if (kv->i64.size() == 1u) { kh = 1u; kw = (uint32_t)kv->i64[0]; }
                else if (kv->i64.size() >= 2u) { kh = (uint32_t)kv->i64[0]; kw = (uint32_t)kv->i64[1]; }
            }
            if (const CpuTensor *sv = get_t(arg("strides"))) {
                if (sv->i64.size() == 1u) { sh = 1u; sw = (uint32_t)sv->i64[0]; }
                else if (sv->i64.size() >= 2u) { sh = (uint32_t)sv->i64[0]; sw = (uint32_t)sv->i64[1]; }
            }
            bool ceil_m = false, excl_pad = true;
            if (const CpuTensor *cm = get_t(arg("ceil_mode"))) ceil_m = (!cm->i64.empty() && cm->i64[0] != 0);
            if (const CpuTensor *ep = get_t(arg("exclude_padding_from_average"))) excl_pad = (!ep->i64.empty() && ep->i64[0] != 0);
            const CpuTensor *pt_t = get_t(arg("pad_type"));
            const CpuTensor *pd_t = get_t(arg("pad"));
            std::string ptype = pt_t ? pt_t->str_val : "valid";
            uint32_t pt = 0u, pb = 0u, pl = 0u, pr = 0u, Ho = 1u, Wo = 1u;
            if (ptype == "same") {
                Ho = (Hi + sh - 1u) / sh;
                Wo = (Wi + sw - 1u) / sw;
                uint32_t ph_tot = ((Ho - 1u) * sh + kh > Hi) ? ((Ho - 1u) * sh + kh - Hi) : 0u;
                uint32_t pw_tot = ((Wo - 1u) * sw + kw > Wi) ? ((Wo - 1u) * sw + kw - Wi) : 0u;
                pt = ph_tot / 2u; pb = ph_tot - pt;
                pl = pw_tot / 2u; pr = pw_tot - pl;
            } else {
                if (pd_t) {
                    if (pd_t->i64.size() == 2u) { pl = (uint32_t)pd_t->i64[0]; pr = (uint32_t)pd_t->i64[1]; }
                    else if (pd_t->i64.size() >= 4u) {
                        pt = (uint32_t)pd_t->i64[0]; pb = (uint32_t)pd_t->i64[1];
                        pl = (uint32_t)pd_t->i64[2]; pr = (uint32_t)pd_t->i64[3];
                    }
                }
                if (ceil_m) {
                    Ho = (Hi + pt + pb >= kh) ? ((Hi + pt + pb - kh + sh - 1u) / sh + 1u) : 1u;
                    Wo = (Wi + pl + pr >= kw) ? ((Wi + pl + pr - kw + sw - 1u) / sw + 1u) : 1u;
                } else {
                    Ho = (Hi + pt + pb >= kh) ? ((Hi + pt + pb - kh) / sh + 1u) : 1u;
                    Wo = (Wi + pl + pr >= kw) ? ((Wi + pl + pr - kw) / sw + 1u) : 1u;
                }
            }
            out.shape = is_1d ? std::vector<uint32_t>{Nb, C, Wo} : std::vector<uint32_t>{Nb, C, Ho, Wo};
            out.f32.resize((size_t)Nb * C * Ho * Wo);
            const bool is_max = (op == "max_pool");
            for (uint32_t n = 0u; n < Nb; ++n) {
                for (uint32_t ci_v = 0u; ci_v < C; ++ci_v) {
                    const float *xp = x->f32.data() + ((size_t)n * C + ci_v) * Hi * Wi;
                    float *yp = out.f32.data() + ((size_t)n * C + ci_v) * Ho * Wo;
                    for (uint32_t oh = 0u; oh < Ho; ++oh) {
                        for (uint32_t ow = 0u; ow < Wo; ++ow) {
                            float acc = is_max ? -std::numeric_limits<float>::infinity() : 0.0f;
                            uint32_t cnt = 0u;
                            for (uint32_t yk = 0u; yk < kh; ++yk) {
                                int32_t ih = (int32_t)(oh * sh + yk) - (int32_t)pt;
                                if (ih < 0 || (uint32_t)ih >= Hi) continue;
                                for (uint32_t xk = 0u; xk < kw; ++xk) {
                                    int32_t iw = (int32_t)(ow * sw + xk) - (int32_t)pl;
                                    if (iw < 0 || (uint32_t)iw >= Wi) continue;
                                    float v = xp[(size_t)ih * Wi + (size_t)iw];
                                    if (is_max) { if (v > acc) acc = v; }
                                    else { acc += v; }
                                    cnt++;
                                }
                            }
                            if (!is_max) {
                                uint32_t denom = excl_pad ? cnt : (kh * kw);
                                acc = denom ? (acc / (float)denom) : 0.0f;
                            }
                            yp[(size_t)oh * Wo + ow] = acc;
                        }
                    }
                }
            }
        } else if (op == "reduce_mean" || op == "reduce_sum" || op == "reduce_max" || op == "reduce_argmax") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: reduce missing x"; return false; }
            const CpuTensor *ax_t = get_t(arg("axes")) ? get_t(arg("axes")) : get_t(arg("axis"));
            const CpuTensor *kd_t = get_t(arg("keep_dims"));
            bool kd = (kd_t && !kd_t->i64.empty() && kd_t->i64[0] != 0);
            size_t rank = x->shape.size();
            std::vector<uint8_t> is_red(rank, 0u);
            int64_t argmax_ax = -1;
            if (ax_t && !ax_t->i64.empty()) {
                for (int64_t a : ax_t->i64) {
                    int64_t aa = (a < 0) ? (a + (int64_t)rank) : a;
                    if (aa >= 0 && (size_t)aa < rank) { is_red[(size_t)aa] = 1u; argmax_ax = aa; }
                }
            } else {
                for (size_t k = 0; k < rank; ++k) is_red[k] = 1u;
            }
            std::vector<uint32_t> nsh, full_sh(rank, 1u);
            size_t red_cnt = 1u;
            for (size_t k = 0; k < rank; ++k) {
                if (is_red[k]) {
                    red_cnt *= x->shape[k];
                    full_sh[k] = 1u;
                    if (kd) nsh.push_back(1u);
                } else {
                    full_sh[k] = x->shape[k];
                    nsh.push_back(x->shape[k]);
                }
            }
            out.shape = nsh;
            size_t ot = 1u;
            for (uint32_t d : full_sh) ot *= d;
            out.f32.assign(ot, (op == "reduce_max") ? -std::numeric_limits<float>::infinity() : 0.0f);
            if (op == "reduce_argmax") { out.dtype = "int32"; out.i64.assign(ot, 0); }
            std::vector<float> best_v;
            if (op == "reduce_argmax") best_v.assign(ot, -std::numeric_limits<float>::infinity());
            auto st_in = cpu_detail::compute_strides(x->shape);
            auto st_out = cpu_detail::compute_strides(full_sh);
            size_t itot = x->elms();
            /* Fast path: reduced axes form one contiguous block -> view as [outer, red, inner].
             * Each output still accumulates its inputs in increasing index order, so results are
             * bit-identical to the generic loop below. */
            size_t rfirst = rank, rlast = 0u;
            for (size_t k2 = 0; k2 < rank; ++k2) if (is_red[k2]) { rfirst = std::min(rfirst, k2); rlast = k2; }
            bool contiguous_red = (rfirst < rank) && op != "reduce_argmax" && x->f32.size() >= itot;
            for (size_t k2 = rfirst; contiguous_red && k2 <= rlast; ++k2) if (!is_red[k2]) contiguous_red = false;
            if (contiguous_red) {
                size_t outer = 1u, inner = 1u;
                for (size_t k2 = 0; k2 < rfirst; ++k2) outer *= x->shape[k2];
                for (size_t k2 = rlast + 1u; k2 < rank; ++k2) inner *= x->shape[k2];
                const float *xs = x->f32.data();
                float *os = out.f32.data();
                const bool is_max = (op == "reduce_max");
                cpu_detail::cpu_par_for(outer, cpu_detail::cpu_par_chunks((double)itot, 1.0e5, outer), [&](size_t o0, size_t o1) {
                    for (size_t o = o0; o < o1; ++o) {
                        float *acc = os + o * inner;
                        const float *src = xs + o * red_cnt * inner;
                        if (inner == 1u && !is_max) {
                            float s = 0.0f;
                            vDSP_sve(src, 1, &s, (vDSP_Length)red_cnt);
                            *acc = s;
                        } else {
                            for (size_t r = 0; r < red_cnt; ++r) {
                                const float *row = src + r * inner;
                                if (is_max) { for (size_t i = 0; i < inner; ++i) if (row[i] > acc[i]) acc[i] = row[i]; }
                                else { for (size_t i = 0; i < inner; ++i) acc[i] += row[i]; }
                            }
                        }
                    }
                });
                itot = 0u; /* skip the generic loop */
            }
            for (size_t ii = 0; ii < itot; ++ii) {
                size_t rem = ii, oi = 0, ax_coord = 0;
                for (size_t k = 0; k < rank; ++k) {
                    size_t coord = rem / st_in[k];
                    rem %= st_in[k];
                    if ((int64_t)k == argmax_ax) ax_coord = coord;
                    if (!is_red[k]) oi += coord * st_out[k];
                }
                float v = x->at_f(ii);
                if (op == "reduce_max") {
                    if (v > out.f32[oi]) out.f32[oi] = v;
                } else if (op == "reduce_argmax") {
                    if (v > best_v[oi]) {
                        best_v[oi] = v;
                        out.i64[oi] = (int64_t)ax_coord;
                        out.f32[oi] = (float)ax_coord;
                    }
                } else {
                    out.f32[oi] += v;
                }
            }
            if (op == "reduce_mean" && red_cnt > 0u) {
                float inv = 1.0f / (float)red_cnt;
                for (size_t oi = 0; oi < ot; ++oi) out.f32[oi] *= inv;
            }
        } else if (op == "upsample_bilinear" || op == "upsample_nearest_neighbor") {
            const CpuTensor *x = get_t(arg("x"));
            if (!x) { if (err_out) *err_out = "cpu ref: upsample missing x"; return false; }
            auto xd4 = normalize_dims4(x->shape);
            uint32_t Nb = xd4[0], C = xd4[1], Hi = xd4[2], Wi = xd4[3];
            const CpuTensor *sfh_t = get_t(arg("scale_factor_height"));
            const CpuTensor *sfw_t = get_t(arg("scale_factor_width"));
            const CpuTensor *ac_t = get_t(arg("align_corners"));
            float sfh = sfh_t ? sfh_t->at_f(0) : 1.0f;
            float sfw = sfw_t ? sfw_t->at_f(0) : 1.0f;
            bool ac = (ac_t && !ac_t->i64.empty() && ac_t->i64[0] != 0);
            uint32_t Ho = (!cpu_detail::has_zero_dim(c.out_shape) && c.out_shape.size() >= 4u)
                              ? c.out_shape[2] : (uint32_t)floorf((float)Hi * sfh + 1e-5f);
            uint32_t Wo = (!cpu_detail::has_zero_dim(c.out_shape) && c.out_shape.size() >= 4u)
                              ? c.out_shape[3] : (uint32_t)floorf((float)Wi * sfw + 1e-5f);
            out.shape = {Nb, C, Ho, Wo};
            alloc_f32(out.f32, (size_t)Nb * C * Ho * Wo);
            const bool is_nearest = (op == "upsample_nearest_neighbor");
            std::vector<uint32_t> y0t(Ho), y1t(Ho), x0t(Wo), x1t(Wo);
            std::vector<float> dyt(Ho), dxt(Wo);
            for (uint32_t oh = 0u; oh < Ho; ++oh) {
                float fy = (ac && Ho > 1u) ? ((float)oh * (float)(Hi - 1u) / (float)(Ho - 1u))
                         : is_nearest      ? ((float)oh * (float)Hi / (float)Ho)
                                           : (((float)oh + 0.5f) * (float)Hi / (float)Ho - 0.5f);
                if (fy < 0.0f) fy = 0.0f;
                if (fy > (float)(Hi - 1u)) fy = (float)(Hi - 1u);
                uint32_t y0 = (uint32_t)fy;
                y0t[oh] = y0;
                y1t[oh] = (y0 + 1u < Hi) ? (y0 + 1u) : y0;
                dyt[oh] = fy - (float)y0;
            }
            for (uint32_t ow = 0u; ow < Wo; ++ow) {
                float fx = (ac && Wo > 1u) ? ((float)ow * (float)(Wi - 1u) / (float)(Wo - 1u))
                         : is_nearest      ? ((float)ow * (float)Wi / (float)Wo)
                                           : (((float)ow + 0.5f) * (float)Wi / (float)Wo - 0.5f);
                if (fx < 0.0f) fx = 0.0f;
                if (fx > (float)(Wi - 1u)) fx = (float)(Wi - 1u);
                uint32_t x0 = (uint32_t)fx;
                x0t[ow] = x0;
                x1t[ow] = (x0 + 1u < Wi) ? (x0 + 1u) : x0;
                dxt[ow] = fx - (float)x0;
            }
            const size_t in_hw = (size_t)Hi * Wi;
            const size_t out_hw = (size_t)Ho * Wo;
            const size_t n_planes = (size_t)Nb * C;
            const size_t u_chunks = cpu_detail::cpu_par_chunks((double)n_planes * out_hw * (is_nearest ? 1.0 : 8.0), 1.5e5, n_planes);
            cpu_detail::cpu_par_for(n_planes, u_chunks, [&](size_t p0, size_t p1) {
                for (size_t pl = p0; pl < p1; ++pl) {
                    const float *xp = x->f32.data() + pl * in_hw;
                    float *yp = out.f32.data() + pl * out_hw;
                    for (uint32_t oh = 0u; oh < Ho; ++oh) {
                        const uint32_t y0 = y0t[oh], y1 = y1t[oh];
                        const float dy = dyt[oh], w0 = 1.0f - dy;
                        const float *r0 = xp + (size_t)y0 * Wi;
                        const float *r1 = xp + (size_t)y1 * Wi;
                        float *dyr = yp + (size_t)oh * Wo;
                        if (is_nearest) {
                            for (uint32_t ow = 0u; ow < Wo; ++ow) dyr[ow] = r0[x0t[ow]];
                        } else {
                            for (uint32_t ow = 0u; ow < Wo; ++ow) {
                                const uint32_t x0 = x0t[ow], x1 = x1t[ow];
                                const float dx = dxt[ow], wx0 = 1.0f - dx;
                                const float v0 = wx0 * r0[x0] + dx * r0[x1];
                                const float v1 = wx0 * r1[x0] + dx * r1[x1];
                                dyr[ow] = w0 * v0 + dy * v1;
                            }
                        }
                    }
                }
            });
        } else {
            if (err_out) *err_out = "cpu ref: unsupported MIL op " + op;
            return false;
        }

        if (trace_fn) {
            trace_fn(ci, op, c.out_name, out.shape, out.f32.data(), out.f32.size());
        }
        env[c.out_name] = std::move(out);
        recycle_dead_inputs(ci);
        if (kProf) {
            auto &pe = prof_ops[prof_key.empty() ? op : prof_key];
            pe.first += std::chrono::duration<double, std::milli>(prof_clock::now() - prof_op_t0).count();
            pe.second += 1u;
        }
    }
    if (kProf) {
        std::vector<std::pair<std::string, std::pair<double, uint32_t>>> v(prof_ops.begin(), prof_ops.end());
        std::sort(v.begin(), v.end(), [](const auto &x, const auto &y) { return x.second.first > y.second.first; });
        fprintf(stderr, "[x1e-cpuref] proc=%s total=%.1fms env_copy=%.1fms ops=%zu:",
                proc.name.c_str(),
                std::chrono::duration<double, std::milli>(prof_clock::now() - prof_t0).count(), prof_env_ms, n_ops);
        for (size_t k = 0; k < v.size() && k < 24; ++k)
            fprintf(stderr, " %s=%.1f/%u", v[k].first.c_str(), v[k].second.first, v[k].second.second);
        fprintf(stderr, "\n");
    }

    if (stop_after_op < proc.calls.size() && stop_after_op > 0u) {
        const std::string &last_out = proc.calls[stop_after_op - 1u].out_name;
        const CpuTensor *t = get_t(last_out);
        if (!t) return false;
        outputs = { *t };
        return true;
    }

    outputs.clear();
    outputs.reserve(proc.return_names.size());
    for (const auto &rn : proc.return_names) {
        const CpuTensor *t = get_t(rn);
        if (!t) {
            if (err_out) *err_out = "cpu ref: missing return tensor " + rn;
            return false;
        }
        outputs.push_back(*t);
    }
    return true;
}

static inline bool read_surface_to_cpu_tensor(IOSurfaceRef srf,
                                              const CpuProcAst::ParamSpec &ps,
                                              CpuTensor &out) {
    if (!srf) return false;
    IOSurfaceLock(srf, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(srf);
    const size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    const OSType fmt = IOSurfaceGetPixelFormat(srf);
    const size_t bpe = IOSurfaceGetBytesPerElement(srf);
    const size_t w_srf = IOSurfaceGetWidth(srf);
    const size_t h_srf = IOSurfaceGetHeight(srf);
    const size_t bpr = IOSurfaceGetBytesPerRow(srf);

    if (ps.dtype == "pixel_buffer_bgra8") {
        uint32_t H = (ps.default_shape.size() >= 2u && ps.default_shape[0] > 0u) ? ps.default_shape[0] : (uint32_t)h_srf;
        uint32_t W = (ps.default_shape.size() >= 2u && ps.default_shape[1] > 0u) ? ps.default_shape[1] : (uint32_t)w_srf;
        if (!base || H == 0u || W == 0u) {
            IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
            return false;
        }
        size_t row_bytes = (size_t)W * 4u;
        size_t eff_bpr = (bpr >= row_bytes) ? bpr : row_bytes;
        out.dtype = "fp32";
        out.shape = {4u, H, W};
        size_t HW = (size_t)H * W;
        out.f32.assign(4u * HW, 0.0f);
        for (uint32_t y = 0u; y < H; ++y) {
            size_t soff = (size_t)y * eff_bpr;
            if (soff + row_bytes > alloc_sz) break;
            const uint8_t *row = base + soff;
            size_t yoff = (size_t)y * W;
            for (uint32_t x = 0u; x < W; ++x) {
                const uint8_t *p = row + (size_t)x * 4u;
                size_t px = yoff + x;
                out.f32[0u * HW + px] = (float)p[0];
                out.f32[1u * HW + px] = (float)p[1];
                out.f32[2u * HW + px] = (float)p[2];
                out.f32[3u * HW + px] = (float)p[3];
            }
        }
        IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
        return true;
    }

    const bool is_f32 = (fmt == 0x4C303066u /* 'L00f' */) || (fmt == 0 && bpe == 4u);
    const size_t esz = is_f32 ? 4u : 2u;

    /* Resolve dynamic '?' shape if present. The procedure's flexible-shape entry (default_shape) is
     * authoritative; only infer from the surface when it is still unresolved. Byte-format surfaces
     * (bpe 1) hold esz bytes per element, so width*height counts bytes, not elements. */
    std::vector<uint32_t> eff_shape = ps.default_shape;
    if (cpu_detail::has_zero_dim(ps.raw_shape) && cpu_detail::has_zero_dim(ps.default_shape) &&
        w_srf > 0 && h_srf > 0) {
        size_t surf_elms = w_srf * h_srf;
        if (bpe == 1u && !is_f32) surf_elms /= esz;
        size_t known = 1u;
        int dyn_idx = -1;
        for (size_t k = 0; k < ps.raw_shape.size(); ++k) {
            if (ps.raw_shape[k] == 0u) dyn_idx = (int)k;
            else known *= ps.raw_shape[k];
        }
        if (dyn_idx >= 0 && known > 0 && (surf_elms % known) == 0u) {
            eff_shape = ps.raw_shape;
            eff_shape[(size_t)dyn_idx] = (uint32_t)(surf_elms / known);
        }
    }
    if (cpu_detail::has_zero_dim(eff_shape)) {
        IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
        return false;
    }

    size_t elms = 1u;
    for (uint32_t d : eff_shape) elms *= d;
    out.dtype = "fp32";
    out.shape = eff_shape;
    out.f32.assign(elms, 0.0f);

    if (base) {
        if (w_srf > 0 && h_srf > 1 && bpr >= w_srf * esz && w_srf * h_srf >= elms &&
            (h_srf - 1u) * bpr + w_srf * esz <= alloc_sz) {
            size_t done = 0u;
            for (size_t r = 0u; r < h_srf && done < elms; ++r) {
                const uint8_t *row = base + r * bpr;
                size_t cnt = std::min<size_t>(w_srf, elms - done);
                if (is_f32) {
                    memcpy(out.f32.data() + done, row, cnt * 4u);
                } else {
                    const uint16_t *u = (const uint16_t *)row;
                    for (size_t c = 0u; c < cnt; ++c) out.f32[done + c] = f16_bits_to_f32(u[c]);
                }
                done += cnt;
            }
        } else if (is_f32) {
            size_t cnt = std::min<size_t>(elms, alloc_sz / 4u);
            memcpy(out.f32.data(), base, cnt * 4u);
        } else {
            size_t cnt = std::min<size_t>(elms, alloc_sz / 2u);
            const uint16_t *u = (const uint16_t *)base;
            for (size_t i = 0u; i < cnt; ++i) out.f32[i] = f16_bits_to_f32(u[i]);
        }
    }
    IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
    return true;
}

namespace cpu_io_detail {
static inline void encode_cpu_tensor_to_raw_bytes(const CpuTensor &t, size_t cap_bytes, std::vector<uint8_t> &out,
                                                  bool prefer_bpr64 = false);
}
static inline void cpu_io_detail_encode_fwd(const CpuTensor &t, size_t cap, std::vector<uint8_t> &out,
                                            bool prefer_bpr64 = false) {
    cpu_io_detail::encode_cpu_tensor_to_raw_bytes(t, cap, out, prefer_bpr64);
}

static inline void write_cpu_tensor_to_surface(const CpuTensor &t, IOSurfaceRef srf, bool prefer_bpr64 = false) {
    if (!srf) return;
    size_t elms = t.f32.size();
    if (elms == 0u) return;
    IOSurfaceLock(srf, 0, nullptr);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(srf);
    const size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    const OSType fmt = IOSurfaceGetPixelFormat(srf);
    const size_t bpe = IOSurfaceGetBytesPerElement(srf);
    const size_t w_srf = IOSurfaceGetWidth(srf);
    const size_t h_srf = IOSurfaceGetHeight(srf);
    const size_t bpr = IOSurfaceGetBytesPerRow(srf);
    const bool is_f32 = (fmt == 0x4C303066u) || (fmt == 0 && bpe == 4u);
    const size_t esz = is_f32 ? 4u : 2u;

    if (base) {
        if (w_srf > 0 && h_srf > 1 && bpr >= w_srf * esz && w_srf * h_srf >= elms &&
            (h_srf - 1u) * bpr + w_srf * esz <= alloc_sz) {
            size_t done = 0u;
            for (size_t r = 0u; r < h_srf && done < elms; ++r) {
                uint8_t *row = base + r * bpr;
                size_t cnt = std::min<size_t>(w_srf, elms - done);
                if (is_f32) {
                    memcpy(row, t.f32.data() + done, cnt * 4u);
                } else {
                    uint16_t *u = (uint16_t *)row;
                    for (size_t c = 0u; c < cnt; ++c) u[c] = f32_to_f16_bits(t.f32[done + c]);
                }
                done += cnt;
            }
        } else if (is_f32) {
            size_t cnt = std::min<size_t>(elms, alloc_sz / 4u);
            memcpy(base, t.f32.data(), cnt * 4u);
        } else {
            /* 1-row byte surfaces (e.g. L008 carrying fp16 rows at 64-byte aligned pitch): use exact
             * requested width when available so 4K-page-rounded alloc_sz cannot alias bpr64 vs compact. */
            const size_t raw_cap = (h_srf == 1u && bpe == 1u && w_srf > 0u && w_srf <= alloc_sz) ? w_srf : alloc_sz;
            std::vector<uint8_t> enc;
            cpu_io_detail_encode_fwd(t, raw_cap, enc, prefer_bpr64);
            if (!enc.empty()) memcpy(base, enc.data(), std::min(enc.size(), alloc_sz));
        }
    }
    IOSurfaceUnlock(srf, 0, nullptr);
}

namespace cpu_io_detail {

static inline size_t align_up_4k(size_t n) {
    return (n + 4095u) & ~4095ULL;
}

static inline bool use_bpr64_for_raw(const std::vector<uint32_t> &shape,
                                     size_t elms,
                                     size_t raw_cap_bytes,
                                     size_t esz,
                                     size_t &out_w,
                                     size_t &out_rows,
                                     size_t &out_bpr64,
                                     bool prefer_bpr64 = false) {
    out_w = (!shape.empty() && shape.back() > 0u) ? shape.back() : elms;
    out_rows = (out_w > 0u) ? (elms / out_w) : 0u;
    out_bpr64 = ((out_w * esz) + 63u) & ~63u;
    if (out_rows > 1u && out_w > 0u && ((out_w * esz) % 64u) != 0u &&
        raw_cap_bytes >= out_bpr64 * out_rows) {
        if (prefer_bpr64) return true;
        if (raw_cap_bytes == out_bpr64 * out_rows && out_bpr64 > out_w * esz) return true;
        size_t a64 = align_up_4k(out_bpr64 * out_rows);
        size_t acmp = align_up_4k(elms * esz);
        if (raw_cap_bytes == a64 && raw_cap_bytes != acmp) return true;
        if (raw_cap_bytes > acmp) return true;
    }
    return false;
}

static inline size_t infer_bgra8_bpr(uint32_t H, uint32_t W, size_t raw_sz) {
    size_t rb = (size_t)W * 4u;
    size_t b64 = (rb + 63u) & ~63u;
    size_t b128 = (rb + 127u) & ~127u;
    size_t b256 = (rb + 255u) & ~255u;
    size_t cands[4] = { rb, b64, b128, b256 };
    for (size_t c : cands) {
        if (align_up_4k(c * (size_t)H) == raw_sz) return c;
    }
    if (raw_sz >= b64 * (size_t)H) return b64;
    return rb;
}

static inline bool decode_raw_bytes_to_cpu_tensor(const uint8_t *raw,
                                                size_t raw_sz,
                                                const CpuProcAst::ParamSpec &ps,
                                                CpuTensor &out) {
    if (!raw || raw_sz == 0u) return false;
    if (ps.dtype == "pixel_buffer_bgra8") {
        uint32_t H = (ps.default_shape.size() >= 2u) ? ps.default_shape[0] : 0u;
        uint32_t W = (ps.default_shape.size() >= 2u) ? ps.default_shape[1] : 0u;
        if (H == 0u || W == 0u) return false;
        size_t row_bytes = (size_t)W * 4u;
        size_t eff_bpr = infer_bgra8_bpr(H, W, raw_sz);
        out.dtype = "fp32";
        out.shape = {4u, H, W};
        size_t HW = (size_t)H * W;
        out.f32.assign(4u * HW, 0.0f);
        for (uint32_t y = 0u; y < H; ++y) {
            size_t soff = (size_t)y * eff_bpr;
            if (soff + row_bytes > raw_sz) break;
            const uint8_t *row = raw + soff;
            size_t yoff = (size_t)y * W;
            for (uint32_t x = 0u; x < W; ++x) {
                const uint8_t *p = row + (size_t)x * 4u;
                size_t px = yoff + x;
                out.f32[0u * HW + px] = (float)p[0];
                out.f32[1u * HW + px] = (float)p[1];
                out.f32[2u * HW + px] = (float)p[2];
                out.f32[3u * HW + px] = (float)p[3];
            }
        }
        return true;
    }

    const size_t esz = (ps.dtype == "fp32") ? 4u : 2u;
    std::vector<uint32_t> eff_shape = ps.default_shape;
    if (cpu_detail::has_zero_dim(ps.raw_shape) && !cpu_detail::has_zero_dim(ps.default_shape)) {
        eff_shape = ps.default_shape;
    } else if (cpu_detail::has_zero_dim(ps.raw_shape)) {
        size_t surf_elms = raw_sz / esz;
        size_t known = 1u;
        int dyn_idx = -1;
        for (size_t k = 0; k < ps.raw_shape.size(); ++k) {
            if (ps.raw_shape[k] == 0u) dyn_idx = (int)k;
            else known *= ps.raw_shape[k];
        }
        if (dyn_idx >= 0 && known > 0u && (surf_elms % known) == 0u) {
            eff_shape = ps.raw_shape;
            eff_shape[(size_t)dyn_idx] = (uint32_t)(surf_elms / known);
        }
    }
    if (eff_shape.empty() || cpu_detail::has_zero_dim(eff_shape)) return false;

    size_t elms = 1u;
    for (uint32_t d : eff_shape) elms *= d;
    out.dtype = "fp32";
    out.shape = eff_shape;
    out.f32.assign(elms, 0.0f);

    /* Explicit MIL tensor_buffer strides take precedence if provided and in-bounds */
    if (ps.strides.size() == eff_shape.size() && !ps.strides.empty()) {
        size_t max_off = 0u;
        for (size_t k = 0u; k < eff_shape.size(); ++k) {
            max_off += (size_t)(eff_shape[k] - 1u) * ps.strides[k];
        }
        if ((max_off + 1u) * esz <= raw_sz) {
            std::vector<uint32_t> c_st = cpu_detail::compute_strides(eff_shape);
            for (size_t i = 0u; i < elms; ++i) {
                size_t sidx = 0u;
                for (size_t k = 0u; k < eff_shape.size(); ++k) {
                    uint32_t coord = (uint32_t)((i / c_st[k]) % eff_shape[k]);
                    sidx += (size_t)coord * ps.strides[k];
                }
                if (esz == 4u) {
                    float v; memcpy(&v, raw + sidx * 4u, 4u);
                    out.f32[i] = v;
                } else {
                    uint16_t u; memcpy(&u, raw + sidx * 2u, 2u);
                    out.f32[i] = f16_bits_to_f32(u);
                }
            }
            return true;
        }
    }

    size_t w = 0u, rows = 0u, bpr64 = 0u;
    if (use_bpr64_for_raw(eff_shape, elms, raw_sz, esz, w, rows, bpr64)) {
        for (size_t r = 0u; r < rows; ++r) {
            const uint8_t *row = raw + r * bpr64;
            if (esz == 4u) {
                memcpy(out.f32.data() + r * w, row, w * 4u);
            } else {
                const uint16_t *u = reinterpret_cast<const uint16_t *>(row);
                for (size_t c = 0u; c < w; ++c) out.f32[r * w + c] = f16_bits_to_f32(u[c]);
            }
        }
    } else if (esz == 4u) {
        size_t cnt = std::min<size_t>(elms, raw_sz / 4u);
        memcpy(out.f32.data(), raw, cnt * 4u);
    } else {
        size_t cnt = std::min<size_t>(elms, raw_sz / 2u);
        const uint16_t *u = reinterpret_cast<const uint16_t *>(raw);
        for (size_t i = 0u; i < cnt; ++i) out.f32[i] = f16_bits_to_f32(u[i]);
    }
    return true;
}

static inline void encode_cpu_tensor_to_raw_bytes(const CpuTensor &t,
                                                  size_t cap_bytes,
                                                  std::vector<uint8_t> &out,
                                                  bool prefer_bpr64) {
    size_t elms = t.f32.size();
    if (elms == 0u || cap_bytes == 0u) { out.clear(); return; }
    if (!t.strides.empty() && t.strides.size() == t.shape.size() && !t.shape.empty()) {
        size_t max_off = 0u;
        for (size_t k = 0u; k < t.shape.size(); ++k) {
            if (t.shape[k] > 0u) max_off += (size_t)(t.shape[k] - 1u) * t.strides[k];
        }
        if ((max_off + 1u) * 2u <= cap_bytes) {
            out.assign(std::min(cap_bytes, (max_off + 1u) * 2u), 0u);
            std::vector<uint32_t> c_st = cpu_detail::compute_strides(t.shape);
            uint16_t *dst = reinterpret_cast<uint16_t *>(out.data());
            for (size_t i = 0u; i < elms; ++i) {
                size_t didx = 0u;
                for (size_t k = 0u; k < t.shape.size(); ++k) {
                    uint32_t coord = (uint32_t)((i / c_st[k]) % std::max<uint32_t>(1u, t.shape[k]));
                    didx += (size_t)coord * t.strides[k];
                }
                if (didx <= max_off) dst[didx] = f32_to_f16_bits(t.f32[i]);
            }
            return;
        }
    }
    size_t w = 0u, rows = 0u, bpr64 = 0u;
    if (use_bpr64_for_raw(t.shape, elms, cap_bytes, 2u, w, rows, bpr64, prefer_bpr64)) {
        out.assign(std::min(cap_bytes, rows * bpr64), 0u);
        for (size_t r = 0u; r < rows; ++r) {
            if (r * bpr64 + w * 2u > out.size()) break;
            uint16_t *u = reinterpret_cast<uint16_t *>(out.data() + r * bpr64);
            for (size_t c = 0u; c < w; ++c) u[c] = f32_to_f16_bits(t.f32[r * w + c]);
        }
    } else {
        size_t cnt = std::min<size_t>(elms, cap_bytes / 2u);
        out.resize(cnt * 2u);
        uint16_t *u = reinterpret_cast<uint16_t *>(out.data());
        for (size_t i = 0u; i < cnt; ++i) u[i] = f32_to_f16_bits(t.f32[i]);
    }
}

} // namespace cpu_io_detail

static inline void read_surface_raw_f32(IOSurfaceRef srf, size_t max_elms, std::vector<float> &out) {
    out.clear();
    if (!srf || max_elms == 0u) return;
    IOSurfaceLock(srf, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(srf);
    const size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    const OSType fmt = IOSurfaceGetPixelFormat(srf);
    const size_t bpe = IOSurfaceGetBytesPerElement(srf);
    const size_t w_srf = IOSurfaceGetWidth(srf);
    const size_t h_srf = IOSurfaceGetHeight(srf);
    const size_t bpr = IOSurfaceGetBytesPerRow(srf);
    const bool is_f32 = (fmt == 0x4C303066u) || (fmt == 0 && bpe == 4u);
    const size_t esz = is_f32 ? 4u : 2u;

    out.assign(max_elms, 0.0f);
    if (base) {
        if (w_srf > 0 && h_srf > 1 && bpr >= w_srf * esz && w_srf * h_srf >= max_elms &&
            (h_srf - 1u) * bpr + w_srf * esz <= alloc_sz) {
            size_t done = 0u;
            for (size_t r = 0u; r < h_srf && done < max_elms; ++r) {
                const uint8_t *row = base + r * bpr;
                size_t cnt = std::min<size_t>(w_srf, max_elms - done);
                if (is_f32) {
                    memcpy(out.data() + done, row, cnt * 4u);
                } else {
                    const uint16_t *u = (const uint16_t *)row;
                    for (size_t c = 0u; c < cnt; ++c) out[done + c] = f16_bits_to_f32(u[c]);
                }
                done += cnt;
            }
        } else if (is_f32) {
            size_t cnt = std::min<size_t>(max_elms, alloc_sz / 4u);
            memcpy(out.data(), base, cnt * 4u);
        } else {
            size_t cnt = std::min<size_t>(max_elms, alloc_sz / 2u);
            const uint16_t *u = (const uint16_t *)base;
            for (size_t i = 0u; i < cnt; ++i) out[i] = f16_bits_to_f32(u[i]);
        }
    }
    IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
}

static inline bool read_surface_raw_f32_by_id(uint32_t sid,
                                              const std::vector<uint32_t> &shape,
                                              size_t max_elms,
                                              std::vector<float> &out) {
    out.clear();
    if (!sid || max_elms == 0u) return false;
    IOSurfaceRef srf = IOSurfaceLookup(sid);
    if (srf) {
        read_surface_raw_f32(srf, max_elms, out);
        CFRelease(srf);
        return !out.empty();
    }
    std::vector<uint8_t> raw;
    if (!dsp_read_iosurface_bytes(sid, raw) || raw.empty()) return false;
    out.assign(max_elms, 0.0f);
    size_t w = 0u, rows = 0u, bpr64 = 0u;
    if (cpu_io_detail::use_bpr64_for_raw(shape, max_elms, raw.size(), 2u, w, rows, bpr64)) {
        size_t done = 0u;
        for (size_t r = 0u; r < rows && done < max_elms; ++r) {
            const uint16_t *u = reinterpret_cast<const uint16_t *>(raw.data() + r * bpr64);
            size_t cnt = std::min<size_t>(w, max_elms - done);
            for (size_t c = 0u; c < cnt; ++c) out[done + c] = f16_bits_to_f32(u[c]);
            done += cnt;
        }
    } else {
        size_t cnt = std::min<size_t>(max_elms, raw.size() / 2u);
        const uint16_t *u = reinterpret_cast<const uint16_t *>(raw.data());
        for (size_t i = 0u; i < cnt; ++i) out[i] = f16_bits_to_f32(u[i]);
    }
    return true;
}

static inline bool run_cpu_mil_surface_ids(const std::shared_ptr<CpuMilProgram> &prog,
                                           uint32_t proc_idx,
                                           const uint32_t *in_sids, size_t n_in,
                                           const uint32_t *out_sids, size_t n_out,
                                           std::vector<CpuTensor> *out_tensors_opt,
                                           const char **err_msg) {
    if (err_msg) *err_msg = nullptr;
    if (!prog || !prog->valid || proc_idx >= prog->procs.size()) {
        if (err_msg) *err_msg = (prog && !prog->fail_reason.empty()) ? prog->fail_reason.c_str() : "cpu mil invalid proc";
        return false;
    }
    const CpuProcAst &proc = prog->procs[proc_idx];
    if (!proc.loaded) {
        if (err_msg) *err_msg = "cpu mil proc not loaded";
        return false;
    }
    if (n_in != proc.inputs.size() || n_out != proc.return_names.size()) {
        if (err_msg) *err_msg = "cpu mil io count mismatch";
        return false;
    }

    std::vector<IOSurfaceRef> in_srfs(n_in, nullptr), out_srfs(n_out, nullptr);
    auto rel = [&]() {
        for (auto s : in_srfs) if (s) CFRelease(s);
        for (auto s : out_srfs) if (s) CFRelease(s);
    };
    std::vector<CpuTensor> in_t(n_in);
    for (size_t i = 0u; i < n_in; ++i) {
        if (!in_sids[i]) {
            rel();
            if (err_msg) *err_msg = "cpu mil null input surface id";
            return false;
        }
        in_srfs[i] = IOSurfaceLookup(in_sids[i]);
        if (in_srfs[i]) {
            if (!read_surface_to_cpu_tensor(in_srfs[i], proc.inputs[i], in_t[i])) {
                rel();
                if (err_msg) *err_msg = "cpu mil input IOSurface read failed";
                return false;
            }
        } else {
            std::vector<uint8_t> raw;
            if (!dsp_read_iosurface_bytes(in_sids[i], raw) ||
                !cpu_io_detail::decode_raw_bytes_to_cpu_tensor(raw.data(), raw.size(), proc.inputs[i], in_t[i])) {
                rel();
                if (err_msg) *err_msg = "cpu mil cross-process input IOSurface read failed";
                return false;
            }
        }
    }
    std::vector<size_t> out_caps(n_out, 0u);
    for (size_t j = 0u; j < n_out; ++j) {
        if (!out_sids[j]) {
            rel();
            if (err_msg) *err_msg = "cpu mil null output surface id";
            return false;
        }
        out_srfs[j] = IOSurfaceLookup(out_sids[j]);
        if (!out_srfs[j] && !dsp_query_iosurface_size(out_sids[j], out_caps[j])) {
            rel();
            if (err_msg) *err_msg = "cpu mil cross-process output IOSurface query failed";
            return false;
        }
    }

    std::vector<CpuTensor> out_t;
    std::string err;
    if (!run_cpu_mil_proc(proc, in_t, out_t, &err)) {
        rel();
        static thread_local std::string tl_cpu_err;
        tl_cpu_err = err.empty() ? "cpu mil execution failed" : err;
        if (err_msg) *err_msg = tl_cpu_err.c_str();
        return false;
    }
    for (size_t j = 0u; j < n_out; ++j) {
        if (out_srfs[j]) {
            write_cpu_tensor_to_surface(out_t[j], out_srfs[j], prog->is_e5_ane_mil);
        } else {
            std::vector<uint8_t> bytes;
            cpu_io_detail::encode_cpu_tensor_to_raw_bytes(out_t[j], out_caps[j], bytes, prog->is_e5_ane_mil);
            if (!bytes.empty() && !dsp_write_iosurface_bytes(out_sids[j], bytes.data(), bytes.size())) {
                rel();
                if (err_msg) *err_msg = "cpu mil cross-process output IOSurface write failed";
                return false;
            }
        }
    }
    if (out_tensors_opt) *out_tensors_opt = std::move(out_t);
    rel();
    return true;
}

} // namespace x1e_ane
