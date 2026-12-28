/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAneCore.hpp: Shared MIL->EXEC_GRAPH compiler, DSP buffer manager, and
 * zero-copy IOSurface execution engine used by both libX1EAneBridge.dylib
 * (per-process swizzle fallback) and x1e-aned (system-wide LaunchDaemon).
 */
#pragma once

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "../x1e_npu.h"
#include "x1e_ane_stats.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace x1e_ane {

// EXEC_GRAPH binds plan, weights and scratch before the external tensors.
static constexpr size_t kGraphArgumentCount = 16u;
static constexpr size_t kGraphSurfaceCount = kGraphArgumentCount - 3u;
static inline bool graph_io_fits(size_t inputs, size_t outputs) {
    return inputs <= kGraphSurfaceCount && outputs <= kGraphSurfaceCount - inputs;
}
// With more outputs than arguments, all outputs share one buffer, each at its byte_off, and the processor hands them out.
static inline bool graph_packs_outputs(size_t inputs, size_t outputs) {
    return !graph_io_fits(inputs, outputs) && inputs && outputs && graph_io_fits(inputs, 1u);
}

static bool ane_log_enabled() {
    static int val = -1;
    if (val < 0) {
        const char *e = getenv("X1E_ANE_LOG");
        val = (e && atoi(e) > 0) ? 1 : 0;
    }
    return val == 1;
}


static inline uint16_t f32_to_f16_bits(float v) {
    __fp16 h = (__fp16)v;
    uint16_t u = 0;
    memcpy(&u, &h, 2);
    return u;
}

static inline float f16_bits_to_f32(uint16_t u) {
    __fp16 h;
    memcpy(&h, &u, 2);
    return (float)h;
}

static void record_bridge_stats(uint64_t compile_ok, uint64_t compile_fb, const char *fb_reason,
                                uint64_t eval_ok, uint64_t eval_err, uint64_t copy_bytes) {
    static std::atomic<uint64_t> pend_compile_ok{0u};
    static std::atomic<uint64_t> pend_compile_fb{0u};
    static std::atomic<uint64_t> pend_eval_ok{0u};
    static std::atomic<uint64_t> pend_eval_err{0u};
    static std::atomic<uint64_t> pend_copy_bytes{0u};
    static std::atomic<uint64_t> last_flush_ms{0u};
    static std::mutex flush_mu;

    if (compile_ok) pend_compile_ok.fetch_add(compile_ok, std::memory_order_relaxed);
    if (compile_fb) pend_compile_fb.fetch_add(compile_fb, std::memory_order_relaxed);
    if (eval_ok) pend_eval_ok.fetch_add(eval_ok, std::memory_order_relaxed);
    if (eval_err) pend_eval_err.fetch_add(eval_err, std::memory_order_relaxed);
    if (copy_bytes) pend_copy_bytes.fetch_add(copy_bytes, std::memory_order_relaxed);

    const uint64_t now_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const bool force = (compile_ok != 0u || compile_fb != 0u || eval_err != 0u);
    const uint64_t prev_ms = last_flush_ms.load(std::memory_order_relaxed);
    if (!force && now_ms - prev_ms < 2000u) return;

    std::unique_lock<std::mutex> lk(flush_mu, std::try_to_lock);
    if (!lk.owns_lock()) {
        if (!force) return;
        lk.lock();
    }
    if (!force && now_ms - last_flush_ms.load(std::memory_order_relaxed) < 2000u) return;
    last_flush_ms.store(now_ms, std::memory_order_relaxed);

    const uint64_t c_ok = pend_compile_ok.exchange(0u, std::memory_order_relaxed);
    const uint64_t c_fb = pend_compile_fb.exchange(0u, std::memory_order_relaxed);
    const uint64_t e_ok = pend_eval_ok.exchange(0u, std::memory_order_relaxed);
    const uint64_t e_err = pend_eval_err.exchange(0u, std::memory_order_relaxed);
    const uint64_t c_bytes = pend_copy_bytes.exchange(0u, std::memory_order_relaxed);

    int fd = open(X1E_ANE_BRIDGE_STATS_PATH, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
    if (fd < 0) return;
    if (flock(fd, LOCK_EX) == 0) {
        x1e_ane_bridge_stats_t st;
        memset(&st, 0, sizeof(st));
        ssize_t n = pread(fd, &st, sizeof(st), 0);
        if (n != (ssize_t)sizeof(st) ||
            st.magic != X1E_ANE_BRIDGE_STATS_MAGIC ||
            st.version != X1E_ANE_BRIDGE_STATS_VER) {
            memset(&st, 0, sizeof(st));
            st.magic = X1E_ANE_BRIDGE_STATS_MAGIC;
            st.version = X1E_ANE_BRIDGE_STATS_VER;
        }
        st.compile_ok += c_ok;
        st.compile_fallback += c_fb;
        st.eval_ok += e_ok;
        st.eval_err += e_err;
        st.host_copy_bytes += c_bytes;
        st.last_update_sec = (uint64_t)time(nullptr);
        if (c_fb && fb_reason && *fb_reason) {
            uint32_t nr = st.n_reasons;
            if (nr > X1E_ANE_MAX_FALLBACK_REASONS) nr = X1E_ANE_MAX_FALLBACK_REASONS;
            int found = -1;
            for (uint32_t i = 0u; i < nr; ++i) {
                if (strncmp(st.reasons[i].reason, fb_reason, sizeof(st.reasons[i].reason) - 1u) == 0) {
                    found = (int)i;
                    break;
                }
            }
            if (found >= 0) {
                st.reasons[found].count += c_fb;
            } else if (nr < X1E_ANE_MAX_FALLBACK_REASONS) {
                memset(&st.reasons[nr], 0, sizeof(st.reasons[nr]));
                snprintf(st.reasons[nr].reason, sizeof(st.reasons[nr].reason), "%s", fb_reason);
                st.reasons[nr].count = c_fb;
                st.n_reasons = nr + 1u;
            }
        }
        (void)pwrite(fd, &st, sizeof(st), 0);
        flock(fd, LOCK_UN);
    }
    close(fd);
}

/* ==================== Dynamic libcdsprpc.dylib Loader (Daemon Auto-Routing) ==================== */

struct NpuRpcApi {
    void *dl = nullptr;
    int (*open)(x1e_npu_session_t **, int) = nullptr;
    void (*close)(x1e_npu_session_t *) = nullptr;
    int (*perf_vote)(x1e_npu_session_t *, uint32_t, uint32_t) = nullptr;
    int (*alloc)(x1e_npu_session_t *, size_t, uint32_t, x1e_npu_buf_t *) = nullptr;
    int (*alloc_flags)(x1e_npu_session_t *, size_t, uint32_t, x1e_npu_buf_t *) = nullptr;
    int (*import_iosurf)(x1e_npu_session_t *, uint32_t, size_t, x1e_npu_buf_t *) = nullptr;
    int (*surface_rw)(x1e_npu_session_t *, uint32_t, int, uint64_t, uint64_t, void *, uint64_t *, uint64_t *) = nullptr;
    void (*free_buf)(x1e_npu_session_t *, x1e_npu_buf_t *) = nullptr;
    int (*module_open)(x1e_npu_session_t *, const char *, uint32_t *, char *, size_t) = nullptr;
    int (*module_close)(x1e_npu_session_t *, uint32_t) = nullptr;
    int (*invoke)(x1e_npu_session_t *, uint32_t, uint32_t, const x1e_npu_arg_t *, uint32_t) = nullptr;
    int (*batch_exec)(x1e_npu_session_t *, uint32_t, uint32_t, const x1e_npu_arg_t *,
                      const x1e_npu_batch_surf_t *, uint32_t, uint32_t, int *) = nullptr;
    bool loaded = false;

    bool ensure() {
        if (loaded) return dl != nullptr;
        loaded = true;
        const char *custom_rpc = getenv("X1E_CDSPRPC_PATH");
        if (custom_rpc && *custom_rpc) dl = dlopen(custom_rpc, RTLD_LAZY | RTLD_LOCAL);
        if (!dl) dl = dlopen("/usr/local/lib/libcdsprpc.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (!dl) dl = dlopen("libcdsprpc.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (!dl) return false;
        open = reinterpret_cast<decltype(open)>(dlsym(dl, "x1e_npu_open"));
        close = reinterpret_cast<decltype(close)>(dlsym(dl, "x1e_npu_close"));
        perf_vote = reinterpret_cast<decltype(perf_vote)>(dlsym(dl, "x1e_npu_perf_vote"));
        alloc = reinterpret_cast<decltype(alloc)>(dlsym(dl, "x1e_npu_alloc"));
        alloc_flags = reinterpret_cast<decltype(alloc_flags)>(dlsym(dl, "x1e_npu_alloc_flags"));
        import_iosurf = reinterpret_cast<decltype(import_iosurf)>(dlsym(dl, "x1e_npu_import_iosurface"));
        surface_rw = reinterpret_cast<decltype(surface_rw)>(dlsym(dl, "x1e_npu_surface_rw"));
        free_buf = reinterpret_cast<decltype(free_buf)>(dlsym(dl, "x1e_npu_free"));
        module_open = reinterpret_cast<decltype(module_open)>(dlsym(dl, "x1e_npu_module_open"));
        module_close = reinterpret_cast<decltype(module_close)>(dlsym(dl, "x1e_npu_module_close"));
        invoke = reinterpret_cast<decltype(invoke)>(dlsym(dl, "x1e_npu_invoke"));
        batch_exec = reinterpret_cast<decltype(batch_exec)>(dlsym(dl, "x1e_npu_batch_exec"));
        return open && close && alloc && free_buf && module_open && module_close && invoke;
    }
};

/* ==================== MIL AST & Graph Compiler ==================== */

struct MilTensor {
    std::string name;
    std::string dtype; /* fp16 / fp32 / int32 / bool / string */
    std::vector<uint32_t> shape;
    std::vector<uint32_t> strides;
    std::vector<uint32_t> buf_shape;
    bool is_const = false;
    bool is_input = false;
    std::vector<float> const_f32;
    std::vector<int64_t> const_i64;
    std::string str_val;
    int alias_of = -1;
};

struct MilOutSpec {
    std::string name;
    std::string dtype;
    std::vector<uint32_t> shape;
    std::vector<uint32_t> strides;
};

struct MilCall {
    std::string out_name;
    std::string out_dtype;
    std::vector<uint32_t> out_shape;
    std::vector<uint32_t> out_strides;
    std::vector<MilOutSpec> extra_outs;
    std::string op_name;
    std::vector<std::pair<std::string, std::string>> args;
    int use_count = 0;
    bool eliminated = false;
};

// How the client lays out a surface. A request carries only surface ids, so this has to come from the network, by the rules
// of the client (checked on an M4 against the description of every surface of the 316 networks of the system).
struct SurfaceLayout {
    enum Type { Half, Unsigned, Signed } type = Half;
    size_t channels = 0;   // of the surface: four for the pixels of a network that reads three
    size_t interleave = 1; // channels that alternate within a row
    float ratio = 1;       // integers hold the value times this
    // Pixels are BGRA bytes. The Neural Engine program scales them and puts them in the order of the network.
    bool swap = false;
    float scale = 1, bias[4] = {};

    bool plain() const { return type == Half && interleave == 1; }
    size_t channel(size_t c) const { return swap && c < 3 ? 2 - c : c; }
    size_t row(size_t width) const { return (width * interleave * (type == Half ? 2 : 1) + 63u) & ~size_t(63); }
    size_t rows(size_t h, size_t n) const { return h * (channels / interleave) * n; }
};

// Between numbers in memory (sizes and strides from the width to the batch) and such a surface.
template <bool to_surface, class T>
static inline void copy_surface(uint8_t *bytes, size_t row, const SurfaceLayout &s, T *data, const std::array<size_t, 4> &size,
                                const std::array<size_t, 4> &stride) {
    for (size_t n = 0; n < size[3]; ++n) for (size_t c = 0; c < size[2]; ++c) {
        const size_t k = s.channel(c), step = s.interleave, plane = n * (s.channels / step) + k / step, sw = stride[0];
        T values[256];
        if (!to_surface && s.type != SurfaceLayout::Half) {
            for (int i = 0; i < 256; ++i) {
                values[i] = s.type == SurfaceLayout::Signed ? T(int8_t(i) / s.ratio) : T(i / s.ratio * s.scale + s.bias[std::min<size_t>(c, 3)]);
            }
        }
        for (size_t h = 0; h < size[1]; ++h) {
            T *line = data + n * stride[3] + c * stride[2] + h * stride[1];
            uint8_t *out = bytes + (plane * size[1] + h) * row;
            if (s.type == SurfaceLayout::Half) {
                auto *half = reinterpret_cast<__fp16 *>(out) + k % step;
                for (size_t w = 0; w < size[0]; ++w) {
                    if (to_surface) half[w * step] = __fp16(line[w * sw]); else line[w * sw] = T(half[w * step]);
                }
                continue;
            }
            out += k % step;
            for (size_t w = 0; w < size[0]; ++w) {
                if (to_surface) {
                    const float v = float(line[w * sw]), x = std::isnan(v) ? 0.f : nearbyintf(v * s.ratio);
                    out[w * step] = s.type == SurfaceLayout::Signed ? uint8_t(int8_t(std::clamp(x, -128.f, 127.f)))
                                                                    : uint8_t(std::clamp(x, 0.f, 255.f));
                } else {
                    line[w * sw] = values[out[w * step]];
                }
            }
        }
    }
}

struct RuntimeTensorDesc {
    std::string name;
    std::string dtype = "fp16";
    std::vector<uint32_t> shape;
    uint32_t elms = 0;
    uint32_t byte_off = 0;
    uint32_t byte_size = 0;
    bool dsp_handles_bpr64 = false;
    SurfaceLayout layout; // of the client. The processor converts anything but plain planes; the shape is NCHW then.

    size_t surface_row() const { return layout.row(shape[3]); }
    size_t surface_rows() const { return layout.rows(shape[2], shape[0]); }
    template <bool to_surface> void convert(uint8_t *surface, void *half) const {
        const size_t n = shape[0], c = shape[1], h = shape[2], w = shape[3];
        copy_surface<to_surface>(surface, surface_row(), layout, static_cast<__fp16 *>(half), {w, h, c, n}, {1, w, w * h, w * h * c});
    }
};

struct SubProc {
#if defined(X1E_ANE_TRACE_TENSORS)
    // Diagnostic-only bindings from the compiler, before serialization and DSP upload.
    std::unordered_map<std::string, uint16_t> trace_tensors;
#endif
    std::string name;
    std::vector<std::string> aliases;
    std::vector<RuntimeTensorDesc> inputs;
    std::vector<RuntimeTensorDesc> outputs;
    uint32_t total_in_bytes = 0;
    uint32_t total_out_bytes = 0;
    uint32_t total_ext_scratch_bytes = 4096u;
    std::vector<uint8_t> exec_plan;

    /* Lazily allocated DSP execution buffers (shares parent plan's buf_wt) */
    bool dsp_ready = false;
    x1e_npu_buf_t buf_plan = {};
    x1e_npu_buf_t buf_scratch = {};
    std::vector<x1e_npu_buf_t> buf_ins;
    std::vector<x1e_npu_buf_t> buf_outs;
};

struct CompiledModelPlan {
    bool checked = false;
    bool supported = false;
    std::string fail_reason;
    std::string base_path;
    std::string proc_name = "main";

    /* Single-procedure fast path fields (used when procs is empty) */
    std::vector<RuntimeTensorDesc> inputs;
    std::vector<RuntimeTensorDesc> outputs;
    uint32_t total_in_bytes = 0;
    uint32_t total_out_bytes = 0;
    uint32_t total_wt_bytes = 0;
    uint32_t total_ext_scratch_bytes = 4096u;

    /* Initial host copies of constant weights (packed + prepacked on DSP once in loadModel) */
    std::vector<uint8_t> host_wt_init;
    struct PrepackJob {
        uint32_t raw_off;
        uint32_t packed_off;
        uint32_t N;
        uint32_t K;
        uint32_t transB;
    };
    std::vector<PrepackJob> prepacks;
    std::vector<uint8_t> exec_plan;

    /* Multi-procedure plans (e.g. FlexibleShapeInformation EnumeratedShapes); shares host_wt_init/prepacks/buf_wt */
    std::deque<SubProc> procs;

    /* Persistent DSP allocations per loaded model */
    bool npu_ready = false;
    x1e_npu_buf_t buf_plan = {};
    x1e_npu_buf_t buf_wt = {};
    x1e_npu_buf_t buf_scratch = {};
    std::vector<x1e_npu_buf_t> buf_ins;
    std::vector<x1e_npu_buf_t> buf_outs;
};

struct BridgeState {
    std::mutex mu;
    NpuRpcApi rpc;
    x1e_npu_session_t *sess = nullptr;
    uint32_t skel_mod = 0;
    std::unordered_map<uintptr_t, std::shared_ptr<CompiledModelPlan>> models;
    x1e_npu_buf_t xfer_plan = {};
    x1e_npu_buf_t xfer_dummy = {};
    x1e_npu_buf_t xfer_stage = {};

    bool ensure_dsp() {
        if (sess && skel_mod) return true;
        if (!rpc.ensure()) return false;
        if (!sess) {
            if (rpc.open(&sess, 1) != 0 || !sess) return false;
            if (rpc.perf_vote) (void)rpc.perf_vote(sess, 1u, 0u);
        }
        if (!skel_mod) {
            char dlerr[256] = {0};
            if (rpc.module_open(sess, "file:///libx1e_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0",
                                &skel_mod, dlerr, sizeof(dlerr)) != 0 || !skel_mod) {
                if (ane_log_enabled()) fprintf(stderr, "[x1e-ane] module_open fail: %s\n", dlerr);
                return false;
            }
        }
        return true;
    }

    void release_plan_bufs(CompiledModelPlan &p) {
        if (!sess) return;
        for (auto &b : p.buf_ins) rpc.free_buf(sess, &b);
        p.buf_ins.clear();
        for (auto &b : p.buf_outs) rpc.free_buf(sess, &b);
        p.buf_outs.clear();
        for (auto &sp : p.procs) {
            for (auto &b : sp.buf_ins) rpc.free_buf(sess, &b);
            sp.buf_ins.clear();
            for (auto &b : sp.buf_outs) rpc.free_buf(sess, &b);
            sp.buf_outs.clear();
            if (sp.dsp_ready) {
                rpc.free_buf(sess, &sp.buf_plan);
                rpc.free_buf(sess, &sp.buf_scratch);
                sp.dsp_ready = false;
            }
        }
        if (p.npu_ready) {
            rpc.free_buf(sess, &p.buf_plan);
            rpc.free_buf(sess, &p.buf_wt);
            rpc.free_buf(sess, &p.buf_scratch);
            p.npu_ready = false;
        }
    }
};

static BridgeState &g_state() {
    static BridgeState *st = new BridgeState();
    return *st;
}

static inline std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

static std::vector<std::string> split_top_level(const std::string &s, char sep) {
    std::vector<std::string> out;
    int depth_p = 0, depth_b = 0, depth_c = 0, depth_a = 0;
    bool in_str = false;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char ch = s[i];
        if (ch == '"' && (i == 0 || s[i - 1] != '\\')) in_str = !in_str;
        if (in_str) continue;
        if (ch == '(') depth_p++;
        else if (ch == ')' && depth_p > 0) depth_p--;
        else if (ch == '[') depth_b++;
        else if (ch == ']' && depth_b > 0) depth_b--;
        else if (ch == '{') depth_c++;
        else if (ch == '}' && depth_c > 0) depth_c--;
        else if (ch == '<') depth_a++;
        else if (ch == '>' && (i == 0 || s[i - 1] != '-') && depth_a > 0) depth_a--;
        else if (ch == sep && depth_p == 0 && depth_b == 0 && depth_c == 0 && depth_a == 0) {
            out.push_back(trim(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    std::string tail = trim(s.substr(start));
    if (!tail.empty()) out.push_back(tail);
    return out;
}

static bool parse_tensor_type(const std::string &ty, std::string &dtype, std::vector<uint32_t> &shape,
                              std::vector<uint32_t> *out_strides = nullptr) {
    dtype.clear();
    shape.clear();
    if (out_strides) out_strides->clear();
    std::string s = trim(ty);
    if (s.rfind("pixel_buffer<", 0) == 0 && s.back() == '>') {
        std::string inner = s.substr(13u, s.size() - 14u);
        dtype = "pixel_buffer_bgra8";
        size_t sp_pos = inner.find("shape");
        size_t lb = (sp_pos != std::string::npos) ? inner.find('[', sp_pos) : std::string::npos;
        size_t rb = (lb != std::string::npos) ? inner.find(']', lb) : std::string::npos;
        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
            std::string dims_str = inner.substr(lb + 1, rb - lb - 1);
            for (const auto &d : split_top_level(dims_str, ',')) {
                std::string dt = trim(d);
                if (!dt.empty()) {
                    if (dt == "?" || !isdigit((unsigned char)dt[0])) shape.push_back(0u);
                    else shape.push_back((uint32_t)strtoul(dt.c_str(), nullptr, 10));
                }
            }
        }
        return true;
    }
    if ((s.rfind("tensor<", 0) == 0 || s.rfind("tensor_buffer<", 0) == 0) && s.back() == '>') {
        size_t prefix_len = (s.rfind("tensor_buffer<", 0) == 0) ? 14u : 7u;
        std::string inner = s.substr(prefix_len, s.size() - prefix_len - 1u);
        size_t comma = inner.find(',');
        if (comma == std::string::npos) {
            dtype = trim(inner);
            return true;
        }
        dtype = trim(inner.substr(0, comma));
        size_t sp_pos = (prefix_len == 14u) ? inner.find("shape", comma) : comma;
        size_t lb = (sp_pos != std::string::npos) ? inner.find('[', sp_pos) : std::string::npos;
        size_t rb = (lb != std::string::npos) ? inner.find(']', lb) : std::string::npos;
        if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
            std::string dims_str = inner.substr(lb + 1, rb - lb - 1);
            for (const auto &d : split_top_level(dims_str, ',')) {
                std::string dt = trim(d);
                if (!dt.empty()) {
                    if (dt == "?" || !isdigit((unsigned char)dt[0])) shape.push_back(0u);
                    else shape.push_back((uint32_t)strtoul(dt.c_str(), nullptr, 10));
                }
            }
        }
        if (prefix_len == 14u && out_strides) {
            size_t st_pos = inner.find("strides", comma);
            size_t slb = (st_pos != std::string::npos) ? inner.find('[', st_pos) : std::string::npos;
            size_t srb = (slb != std::string::npos) ? inner.find(']', slb) : std::string::npos;
            if (slb != std::string::npos && srb != std::string::npos && srb > slb) {
                std::string st_str = inner.substr(slb + 1, srb - slb - 1);
                for (const auto &d : split_top_level(st_str, ',')) {
                    if (!d.empty()) out_strides->push_back((uint32_t)strtoul(d.c_str(), nullptr, 10));
                }
            }
        }
        return true;
    }
    if (s == "fp16" || s == "fp32" || s == "int32" || s == "uint32" || s == "bool" || s == "string" ||
        s == "int8" || s == "uint8" || s == "int4" || s == "uint4" || s == "int16" || s == "uint16" ||
        s == "int64" || s == "uint64") {
        dtype = s;
        return true;
    }
    return false;
}

/* Compute padded physical buffer dimensions from MIL tensor_buffer shape + strides.
 * Returns true when strides carry non-compact row/slice alignment padding. */
static bool compute_strided_buf_shape(const std::vector<uint32_t> &shape,
                                      const std::vector<uint32_t> &strides,
                                      std::vector<uint32_t> &buf_shape,
                                      uint32_t &buf_elms) {
    buf_shape = shape;
    buf_elms = 1u;
    for (uint32_t d : shape) buf_elms *= (d ? d : 1u);
    if (shape.empty() || strides.size() != shape.size() || strides.back() != 1u) return false;
    std::vector<uint32_t> bsh(shape.size(), 1u);
    bsh[0] = shape[0];
    for (size_t k = 1; k < shape.size(); ++k) {
        if (strides[k] == 0u || strides[k - 1] < shape[k] * strides[k] ||
            (strides[k - 1] % strides[k]) != 0u) {
            return false;
        }
        bsh[k] = strides[k - 1] / strides[k];
    }
    if (bsh == shape) return false;
    buf_shape = std::move(bsh);
    buf_elms = shape[0] * strides[0];
    return true;
}

static std::string unquote(const std::string &s) {
    std::string t = trim(s);
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') return t.substr(1, t.size() - 2);
    return t;
}

static void parse_numeric_list(const std::string &raw, std::vector<float> &f_out, std::vector<int64_t> &i_out) {
    std::string t = trim(raw);
    if (t == "true") { f_out.push_back(1.0f); i_out.push_back(1); return; }
    if (t == "false") { f_out.push_back(0.0f); i_out.push_back(0); return; }
    if (!t.empty() && (t.front() == '[' || t.front() == '(')) {
        if ((t.front() == '[' && t.back() == ']') || (t.front() == '(' && t.back() == ')')) {
            t = t.substr(1, t.size() - 2);
            for (const auto &item : split_top_level(t, ',')) {
                parse_numeric_list(item, f_out, i_out);
            }
            return;
        }
    }
    if (t.empty()) return;
    double dv = strtod(t.c_str(), nullptr);
    long long iv = strtoll(t.c_str(), nullptr, 10);
    f_out.push_back((float)dv);
    i_out.push_back((int64_t)iv);
}

static bool load_blobfile_weights(const std::string &base_path, uint64_t offset,
                                  uint32_t n_elms, const std::string &dtype,
                                  std::vector<float> &out_f32,
                                  std::vector<int64_t> *out_i64 = nullptr,
                                  const std::string &explicit_path = "") {
    std::vector<std::string> candidates;
    if (!explicit_path.empty()) {
        if (explicit_path[0] == '/') {
            candidates.push_back(explicit_path);
        } else if (explicit_path.rfind("@model_path/", 0) == 0) {
            std::string rel = explicit_path.substr(12);
            if (!base_path.empty()) candidates.push_back(base_path + "/" + rel);
            candidates.push_back(rel);
        } else if (!base_path.empty()) {
            candidates.push_back(base_path + "/" + explicit_path);
        }
    }
    candidates.push_back(base_path + "/weights/weight.bin");
    candidates.push_back(base_path + "/weight.bin");
    candidates.push_back(base_path + "/weights/weights.bin");
    candidates.push_back(base_path + "/weights.bin");
    candidates.push_back(base_path + "/../../weights/weights.bin");
    candidates.push_back(base_path + "/../../weights/weight.bin");
    FILE *fp = nullptr;
    for (const auto &cand : candidates) {
        fp = fopen(cand.c_str(), "rb");
        if (fp) break;
    }
    if (!fp) return false;
    if (fseek(fp, (long)offset, SEEK_SET) != 0) { fclose(fp); return false; }

    /* Apple MIL BLOBFILE chunk header is 64 bytes: u32 magic/type, ..., u64 size (or dataOffset at +16/+24).
     * Handle both direct offset pointing to 64B header or raw payload. */
    uint8_t hdr[64];
    if (fread(hdr, 1, 64, fp) != 64) { fclose(fp); return false; }
    uint32_t magic = 0;
    memcpy(&magic, hdr, 4);
    uint64_t payload_off = offset;
    /* Standard CoreML BLOBFILE metadata header starts with sentinel 0xDEADBEEF at hdr[0..3] */
    if (magic == 0xDEADBEEFu) {
        uint64_t data_off = 0;
        memcpy(&data_off, hdr + 16, 8);
        payload_off = (data_off >= offset + 64u) ? data_off : (offset + 64u);
    } else {
        payload_off = offset + 64u;
    }
    if (fseek(fp, (long)payload_off, SEEK_SET) != 0) { fclose(fp); return false; }
    out_f32.resize(n_elms);
    if (out_i64) out_i64->clear();
    if (dtype == "fp32" || dtype == "float32") {
        if (fread(out_f32.data(), sizeof(float), n_elms, fp) != n_elms) { fclose(fp); return false; }
    } else if (dtype == "int8") {
        std::vector<int8_t> tmp(n_elms);
        if (fread(tmp.data(), 1, n_elms, fp) != n_elms) { fclose(fp); return false; }
        if (out_i64) out_i64->resize(n_elms);
        for (uint32_t i = 0; i < n_elms; ++i) { out_f32[i] = (float)tmp[i]; if (out_i64) (*out_i64)[i] = tmp[i]; }
    } else if (dtype == "uint8") {
        std::vector<uint8_t> tmp(n_elms);
        if (fread(tmp.data(), 1, n_elms, fp) != n_elms) { fclose(fp); return false; }
        if (out_i64) out_i64->resize(n_elms);
        for (uint32_t i = 0; i < n_elms; ++i) { out_f32[i] = (float)tmp[i]; if (out_i64) (*out_i64)[i] = tmp[i]; }
    } else if (dtype == "int4" || dtype == "uint4") {
        size_t nb = ((size_t)n_elms + 1u) >> 1;
        std::vector<uint8_t> tmp(nb);
        if (fread(tmp.data(), 1, nb, fp) != nb) { fclose(fp); return false; }
        if (out_i64) out_i64->resize(n_elms);
        bool is_s = (dtype == "int4");
        for (uint32_t i = 0; i < n_elms; ++i) {
            uint8_t b = tmp[i >> 1];
            int nib = (i & 1u) ? ((b >> 4) & 0xF) : (b & 0xF);
            int val = (is_s && (nib & 8)) ? (nib - 16) : nib;
            out_f32[i] = (float)val;
            if (out_i64) (*out_i64)[i] = val;
        }
    } else if (dtype == "int16") {
        std::vector<int16_t> tmp(n_elms);
        if (fread(tmp.data(), 2, n_elms, fp) != n_elms) { fclose(fp); return false; }
        if (out_i64) out_i64->resize(n_elms);
        for (uint32_t i = 0; i < n_elms; ++i) { out_f32[i] = (float)tmp[i]; if (out_i64) (*out_i64)[i] = tmp[i]; }
    } else if (dtype == "uint16") {
        std::vector<uint16_t> tmp(n_elms);
        if (fread(tmp.data(), 2, n_elms, fp) != n_elms) { fclose(fp); return false; }
        if (out_i64) out_i64->resize(n_elms);
        for (uint32_t i = 0; i < n_elms; ++i) { out_f32[i] = (float)tmp[i]; if (out_i64) (*out_i64)[i] = tmp[i]; }
    } else if (dtype == "int32" || dtype == "uint32") {
        std::vector<int32_t> tmp(n_elms);
        if (fread(tmp.data(), 4, n_elms, fp) != n_elms) { fclose(fp); return false; }
        if (out_i64) out_i64->resize(n_elms);
        for (uint32_t i = 0; i < n_elms; ++i) {
            int64_t v = (dtype == "uint32") ? (int64_t)(uint32_t)tmp[i] : (int64_t)tmp[i];
            out_f32[i] = (float)v;
            if (out_i64) (*out_i64)[i] = v;
        }
    } else {
        std::vector<uint16_t> tmp(n_elms);
        if (fread(tmp.data(), sizeof(uint16_t), n_elms, fp) != n_elms) { fclose(fp); return false; }
        for (uint32_t i = 0; i < n_elms; ++i) out_f32[i] = f16_bits_to_f32(tmp[i]);
    }
    fclose(fp);
    return true;
}

static inline uint32_t tensor_elms(const std::vector<uint32_t> &s) {
    uint32_t e = 1u;
    for (uint32_t d : s) e *= (d ? d : 1u);
    return e;
}

static inline std::array<uint32_t, 4> normalize_dims4(const std::vector<uint32_t> &s) {
    if (s.empty()) return {1u, 1u, 1u, 1u};
    if (s.size() == 1) return {1u, 1u, 1u, s[0]};
    if (s.size() == 2) return {1u, 1u, s[0], s[1]};
    if (s.size() == 3) return {1u, s[0], s[1], s[2]};
    if (s.size() == 4) return {s[0], s[1], s[2], s[3]};
    uint32_t lead = 1u;
    for (size_t i = 0; i + 3 < s.size(); ++i) lead *= s[i];
    return {lead, s[s.size() - 3], s[s.size() - 2], s[s.size() - 1]};
}

struct ParsedMilFunc {
    std::string name;
    std::string sig_params;
    std::string func_attrs;
    std::string body;
    std::vector<std::string> return_names;
};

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

static inline bool try_a_prepack_nchw_conv(uint32_t Nb, uint32_t Ci, uint32_t Hi, uint32_t Wi,
                                           uint32_t Co, uint32_t KH, uint32_t KW,
                                           uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                                           uint32_t Ho, uint32_t Wo, uint32_t groups,
                                           bool kw_padded, const std::vector<float> &wvals,
                                           std::vector<uint16_t> &out_packed) {
    if (groups == 0u || (Ci % groups) || (Co % groups) || Wo == 0u || Ho == 0u || Nb == 0u) return false;
    const uint32_t ci_g = Ci / groups, co_g = Co / groups;
    if (KH == 1u && KW == 1u && sh == 1u && sw == 1u && ph == 0u && pw == 0u && groups == 1u && Nb == 1u) {
        if (Co > 2048u || Ci > 2048u || (Ho * Wo == 1u && Co > 512u)) return false;
        const size_t n_mt = (Co + 31u) >> 5, n_kt = (Ci + 31u) >> 5;
        if ((n_mt * n_kt * 1024u) * 2u > 8u * 1024u * 1024u) return false;
        std::vector<uint16_t> raw(wvals.size());
        for (size_t i = 0u; i < wvals.size(); ++i) raw[i] = f32_to_f16_bits(wvals[i]);
        out_packed.clear();
        pack_hmx_a_rm_f16(raw.data(), Co, Ci, Ci, out_packed);
        return true;
    }
    const uint32_t W_tile = (Wo > 512u) ? 512u : Wo;
    const uint32_t Wo_pad = (W_tile + 31u) & ~31u;
    const uint32_t rows_tot = Nb * Ho;
    if (Wo_pad > 512u || Wo_pad == 0u) return false;
    if (groups > 1u && (co_g > 128u || ci_g < 4u)) return false;
    const uint32_t rowpack = ((sw == 1u || sw == 2u) && KW >= 2u) ? 1u : 0u;
    const uint32_t KW_e = rowpack ? (KW + (KW & 1u)) : KW;
    const uint32_t Kg_e = ci_g * KH * KW_e;
    const uint32_t Kg_w = kw_padded ? Kg_e : (ci_g * KH * KW);
    const uint32_t buf_len = rowpack ? ((Wo * sw + KW_e + 128u + pw + Wi + 63u) & ~63u) : 0u;
    uint32_t G = 1u;
    if (groups > 1u) { G = 128u / co_g; if (G > groups) G = groups; if (G == 0u) G = 1u; }
    uint32_t Co_blk = (groups > 1u) ? (G * co_g) : ((Co > 512u) ? 512u : Co);
    const size_t kSafeScratchCap = 2600000u;
    const uint32_t K_blk = (groups > 1u) ? (G * Kg_e) : Kg_e;
    const size_t K_pad = ((size_t)K_blk + 31u) & ~(size_t)31u;
    const size_t M_pad = ((size_t)Co_blk + 31u) & ~(size_t)31u;
    const size_t need_min = (M_pad * K_pad + (size_t)Wo_pad * K_pad + M_pad * Wo_pad) * 2u +
                            K_pad * 8u + 4u * (size_t)buf_len * 2u + 8192u;
    if (need_min > kSafeScratchCap) return false;

    std::vector<uint16_t> raw(wvals.size());
    for (size_t i = 0u; i < wvals.size(); ++i) raw[i] = f32_to_f16_bits(wvals[i]);
    out_packed.clear();
    if (groups == 1u && (KW_e == KW || kw_padded)) {
        for (uint32_t co0 = 0u; co0 < Co; co0 += Co_blk) {
            uint32_t co_cur = std::min<uint32_t>(Co_blk, Co - co0);
            pack_hmx_a_rm_f16(raw.data() + (size_t)co0 * Kg_w, co_cur, Kg_e, Kg_w, out_packed);
        }
        return true;
    }
    std::vector<uint16_t> stage;
    for (uint32_t co0 = 0u; co0 < Co; co0 += Co_blk) {
        const uint32_t co_cur = std::min<uint32_t>(Co_blk, Co - co0);
        const uint32_t g_cur = (groups > 1u) ? (co_cur / co_g) : 1u;
        const uint32_t K_cur = g_cur * Kg_e;
        stage.assign((size_t)co_cur * K_cur, 0u);
        uint32_t gl = 0u, in_g = 0u;
        for (uint32_t r = 0u; r < co_cur; ++r) {
            const uint16_t *wr = raw.data() + (size_t)(co0 + r) * Kg_w;
            uint16_t *sr = stage.data() + (size_t)r * K_cur + (size_t)gl * Kg_e;
            if (KW_e == KW || kw_padded) {
                memcpy(sr, wr, (size_t)Kg_e * 2u);
            } else {
                for (uint32_t t = 0u; t < ci_g * KH; ++t)
                    memcpy(sr + (size_t)t * KW_e, wr + (size_t)t * KW, (size_t)KW * 2u);
            }
            if (groups > 1u && ++in_g == co_g) { in_g = 0u; ++gl; }
        }
        pack_hmx_a_rm_f16(stage.data(), co_cur, K_cur, K_cur, out_packed);
    }
    return true;
}

/* 3x3 / stride 1 / pad 1 convs for the skel's implicit-GEMM path (X1E_NPU_CONV_FLAG_IG3, skel ABI >= 0x00010012).
 * Layout per C_out block (same blocking as x1e_hmx_conv3x3_ig3): for dy 0..2, HMX A tiles of rows
 * [co, (local group, ic, kw)] with kw padded 3 -> 4 (4th tap zero), block-diagonal over the G batched groups.
 * wvals is [Co, Ci_g, 3, 3], or [Co, Ci_g, 3, 4] when kw_padded. */
static inline bool try_a_prepack_ig3_conv(uint32_t Nb, uint32_t Ci, uint32_t Hi, uint32_t Wi,
                                          uint32_t Co, uint32_t KH, uint32_t KW,
                                          uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                                          uint32_t Ho, uint32_t Wo, uint32_t groups,
                                          bool kw_padded, const std::vector<float> &wvals,
                                          std::vector<uint16_t> &out_packed, bool allow_s2 = false) {
    if (KH != 3u || KW != 3u || sh != sw || !(sh == 1u || (allow_s2 && sh == 2u)) || ph != 1u || pw != 1u) return false;
    if (Nb != 1u || Ho != (Hi + 2u * ph - 3u) / sh + 1u || Wo != (Wi + 2u * pw - 3u) / sw + 1u ||
        Wo == 0u || Wo > 512u || Ho == 0u) return false;
    if (groups == 0u || (Ci % groups) || (Co % groups)) return false;
    const uint32_t ci_g = Ci / groups, co_g = Co / groups;
    if (groups > 1u && (co_g > 128u || ci_g < 4u)) return false;
    const uint32_t kw_src = kw_padded ? 4u : 3u;
    if (wvals.size() != (size_t)Co * ci_g * 3u * kw_src) return false;
    uint32_t G = 1u;
    if (groups > 1u) { G = 128u / co_g; if (G > groups) G = groups; if (G == 0u) G = 1u; }
    const uint32_t Co_blk = (groups > 1u) ? G * co_g : std::min<uint32_t>(Co, 512u);
    const uint32_t Wo_pad = (Wo + 31u) & ~31u;
    const size_t K_pad = ((size_t)((groups > 1u) ? G * ci_g : Ci) * 4u + 31u) & ~(size_t)31u;
    const size_t M_pad = ((size_t)Co_blk + 31u) & ~(size_t)31u;
    const uint32_t buf_len = (Wo_pad * sw + 256u) & ~63u;
    const size_t need_min = (3u * M_pad * K_pad + 3u * (size_t)Wo_pad * K_pad + M_pad * Wo_pad) * 2u +
                            4u * (size_t)buf_len * 2u + 8192u;
    if (need_min > 2600000u) return false;
    const uint32_t Kd = ci_g * 4u;
    out_packed.clear();
    std::vector<uint16_t> stage;
    for (uint32_t co0 = 0u; co0 < Co; co0 += Co_blk) {
        const uint32_t co_cur = std::min<uint32_t>(Co_blk, Co - co0);
        const uint32_t K_cur = ((groups > 1u) ? co_cur / co_g : 1u) * Kd;
        for (uint32_t dy = 0u; dy < 3u; ++dy) {
            stage.assign((size_t)co_cur * K_cur, 0u);
            uint32_t gl = 0u, in_g = 0u;
            for (uint32_t r = 0u; r < co_cur; ++r) {
                uint16_t *sr = stage.data() + (size_t)r * K_cur + (size_t)gl * Kd;
                for (uint32_t ic = 0u; ic < ci_g; ++ic) {
                    const float *w = wvals.data() + (((size_t)(co0 + r) * ci_g + ic) * 3u + dy) * kw_src;
                    for (uint32_t kw = 0u; kw < 3u; ++kw) sr[ic * 4u + kw] = f32_to_f16_bits(w[kw]);
                }
                if (groups > 1u && ++in_g == co_g) { in_g = 0u; ++gl; }
            }
            pack_hmx_a_rm_f16(stage.data(), co_cur, K_cur, K_cur, out_packed);
        }
    }
    return true;
}

struct WtDedupState {
    std::vector<uint8_t> &wt_buf;
    std::vector<CompiledModelPlan::PrepackJob> &prepacks;
    struct WtEntry { uint32_t off; uint32_t raw_bytes; };
    struct PkEntry {
        uint32_t raw_off;
        uint32_t pk_off;
        uint32_t raw_bytes;
        uint32_t N;
        uint32_t K;
        uint32_t transB;
    };
    std::unordered_map<uint64_t, std::vector<WtEntry>> by_hash;
    std::unordered_map<uint64_t, std::vector<PkEntry>> pk_by_hash;

    static uint64_t hash_bytes(const void *p, size_t n) {
        uint64_t h = 14695981039346656037ULL;
        const uint8_t *b = static_cast<const uint8_t *>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
        return h;
    }

    uint32_t intern_raw(const void *data, uint32_t bytes) {
        uint64_t h = hash_bytes(data, bytes);
        auto &vec = by_hash[h];
        for (const auto &e : vec) {
            if (e.raw_bytes == bytes && e.off + bytes <= wt_buf.size() &&
                (bytes == 0u || memcmp(wt_buf.data() + e.off, data, bytes) == 0)) {
                return e.off;
            }
        }
        uint32_t off = (uint32_t)wt_buf.size();
        uint32_t aligned = (bytes + 127u) & ~127u;
        wt_buf.resize(off + aligned, 0u);
        if (bytes > 0u) memcpy(wt_buf.data() + off, data, bytes);
        vec.push_back({ off, bytes });
        return off;
    }

    uint32_t intern_prepack(const uint16_t *raw_f16, uint32_t raw_bytes,
                            uint32_t N, uint32_t K, uint32_t transB) {
        uint64_t h = hash_bytes(raw_f16, raw_bytes) ^ ((uint64_t)N << 32) ^ ((uint64_t)K << 1) ^ transB;
        auto &vec = pk_by_hash[h];
        for (const auto &e : vec) {
            if (e.raw_bytes == raw_bytes && e.N == N && e.K == K && e.transB == transB &&
                e.raw_off + raw_bytes <= wt_buf.size() &&
                (raw_bytes == 0u || memcmp(wt_buf.data() + e.raw_off, raw_f16, raw_bytes) == 0)) {
                return e.pk_off;
            }
        }
        uint32_t raw_off = (uint32_t)wt_buf.size();
        uint32_t raw_al = (raw_bytes + 127u) & ~127u;
        uint32_t pk_bytes = (((N + 31u) >> 5) * ((K + 31u) >> 5)) * 2048u;
        uint32_t pk_al = (pk_bytes + 127u) & ~127u;
        wt_buf.resize(raw_off + raw_al + pk_al, 0u);
        if (raw_bytes > 0u) memcpy(wt_buf.data() + raw_off, raw_f16, raw_bytes);
        uint32_t pk_off = raw_off + raw_al;
        prepacks.push_back({ raw_off, pk_off, N, K, transB });
        vec.push_back({ raw_off, pk_off, raw_bytes, N, K, transB });
        return pk_off;
    }
};

using ShapeDict = std::unordered_map<std::string, std::vector<uint32_t>>;

static void parse_param_shape_dict(const std::string &dict_body, ShapeDict &out_map) {
    size_t pos = 0u;
    while (pos < dict_body.size()) {
        size_t lb = dict_body.find('{', pos);
        if (lb == std::string::npos) break;
        int bd = 0;
        bool ins = false;
        size_t rb = std::string::npos;
        for (size_t k = lb; k < dict_body.size(); ++k) {
            char ch = dict_body[k];
            if (ch == '"' && (k == 0 || dict_body[k - 1] != '\\')) ins = !ins;
            if (ins) continue;
            if (ch == '{') bd++;
            else if (ch == '}' && --bd == 0) { rb = k; break; }
        }
        if (rb == std::string::npos) break;
        std::string entry = dict_body.substr(lb + 1u, rb - lb - 1u);
        size_t q1 = entry.find('"'), q2 = (q1 != std::string::npos) ? entry.find('"', q1 + 1u) : std::string::npos;
        size_t lbr = (q2 != std::string::npos) ? entry.find('[', q2) : std::string::npos;
        size_t rbr = (lbr != std::string::npos) ? entry.find(']', lbr) : std::string::npos;
        if (q1 != std::string::npos && q2 != std::string::npos && lbr != std::string::npos && rbr != std::string::npos) {
            std::string pname = entry.substr(q1 + 1u, q2 - q1 - 1u);
            std::vector<uint32_t> pdims;
            for (const auto &d : split_top_level(entry.substr(lbr + 1u, rbr - lbr - 1u), ',')) {
                std::string dt = trim(d);
                if (!dt.empty()) pdims.push_back((uint32_t)strtoul(dt.c_str(), nullptr, 10));
            }
            if (!pname.empty() && !pdims.empty()) out_map[pname] = std::move(pdims);
        }
        pos = rb + 1u;
    }
}

static bool find_braced_inner(const std::string &src, size_t start_pos, std::string &out_inner, size_t *out_end = nullptr) {
    size_t lb = src.find('{', start_pos);
    if (lb == std::string::npos) return false;
    int bd = 0;
    bool ins = false;
    for (size_t k = lb; k < src.size(); ++k) {
        char ch = src[k];
        if (ch == '"' && (k == 0 || src[k - 1] != '\\')) ins = !ins;
        if (ins) continue;
        if (ch == '{') bd++;
        else if (ch == '}' && --bd == 0) {
            out_inner = src.substr(lb + 1u, k - lb - 1u);
            if (out_end) *out_end = k;
            return true;
        }
    }
    return false;
}

static void parse_flexible_shapes(const std::string &func_attrs,
                                  ShapeDict &default_shapes,
                                  std::vector<std::pair<std::string, ShapeDict>> &enum_shapes) {
    default_shapes.clear();
    enum_shapes.clear();
    if (func_attrs.empty()) return;

    size_t ds = func_attrs.find("\"DefaultShapes\"");
    std::string def_dict;
    if (ds != std::string::npos && find_braced_inner(func_attrs, ds, def_dict)) {
        parse_param_shape_dict(def_dict, default_shapes);
    }

    size_t es = func_attrs.find("\"EnumeratedShapes\"");
    std::string enum_dict;
    if (es != std::string::npos && find_braced_inner(func_attrs, es, enum_dict)) {
        size_t pos = 0u;
        while (pos < enum_dict.size()) {
            size_t lb = enum_dict.find('{', pos);
            if (lb == std::string::npos) break;
            int bd = 0;
            bool ins = false;
            size_t rb = std::string::npos;
            for (size_t k = lb; k < enum_dict.size(); ++k) {
                char ch = enum_dict[k];
                if (ch == '"' && (k == 0 || enum_dict[k - 1] != '\\')) ins = !ins;
                if (ins) continue;
                if (ch == '{') bd++;
                else if (ch == '}' && --bd == 0) { rb = k; break; }
            }
            if (rb == std::string::npos) break;
            std::string entry = enum_dict.substr(lb + 1u, rb - lb - 1u);
            size_t q1 = entry.find('"');
            size_t q2 = (q1 != std::string::npos) ? entry.find('"', q1 + 1u) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1u) {
                std::string key = entry.substr(q1 + 1u, q2 - q1 - 1u);
                std::string inner_dict;
                if (find_braced_inner(entry, q2 + 1u, inner_dict)) {
                    ShapeDict sdict;
                    parse_param_shape_dict(inner_dict, sdict);
                    if (!sdict.empty()) enum_shapes.emplace_back(std::move(key), std::move(sdict));
                }
            }
            pos = rb + 1u;
        }
    }
}

static bool is_ident_char(char ch) {
    return isalnum((unsigned char)ch) || ch == '_';
}

static std::vector<ParsedMilFunc> parse_mil_functions(const std::string &clean) {
    std::vector<ParsedMilFunc> funcs;
    int brace_depth = 0;
    bool in_str = false;
    for (size_t i = 0; i < clean.size(); ++i) {
        char ch = clean[i];
        if (ch == '"' && (i == 0 || clean[i - 1] != '\\')) {
            in_str = !in_str;
            continue;
        }
        if (in_str) continue;
        if (ch == '{') { brace_depth++; continue; }
        if (ch == '}') { if (brace_depth > 0) brace_depth--; continue; }

        if (brace_depth <= 1 && i + 5u <= clean.size() && clean.compare(i, 4u, "func") == 0 &&
            (i == 0 || !is_ident_char(clean[i - 1])) && isspace((unsigned char)clean[i + 4])) {
            size_t np = i + 5u;
            while (np < clean.size() && isspace((unsigned char)clean[np])) np++;
            size_t sig_lp = clean.find('(', np);
            if (sig_lp == std::string::npos) break;
            std::string raw_name = clean.substr(np, sig_lp - np);
            size_t lang_lt = raw_name.find('<');
            if (lang_lt != std::string::npos) raw_name = raw_name.substr(0, lang_lt);
            raw_name = trim(raw_name);
            if (raw_name.empty()) continue;

            int pd = 0;
            bool ins_sig = false;
            size_t sig_rp = sig_lp;
            for (; sig_rp < clean.size(); ++sig_rp) {
                char sc = clean[sig_rp];
                if (sc == '"' && (sig_rp == 0 || clean[sig_rp - 1] != '\\')) ins_sig = !ins_sig;
                if (ins_sig) continue;
                if (sc == '(') pd++;
                else if (sc == ')' && --pd == 0) break;
            }
            if (sig_rp >= clean.size()) break;

            std::string func_attrs;
            size_t scan_pos = sig_rp + 1u;
            while (scan_pos < clean.size() && isspace((unsigned char)clean[scan_pos])) scan_pos++;
            if (scan_pos < clean.size() && clean[scan_pos] == '[') {
                size_t attr_start = scan_pos;
                int bd = 0;
                bool ins = false;
                for (; scan_pos < clean.size(); ++scan_pos) {
                    char ac = clean[scan_pos];
                    if (ac == '"' && (scan_pos == 0 || clean[scan_pos - 1] != '\\')) ins = !ins;
                    if (ins) continue;
                    if (ac == '[') bd++;
                    else if (ac == ']' && --bd == 0) { scan_pos++; break; }
                }
                func_attrs = clean.substr(attr_start, scan_pos - attr_start);
            }

            size_t body_lb = clean.find('{', scan_pos);
            if (body_lb == std::string::npos) break;
            size_t body_end = std::string::npos;
            {
                int cd = 0;
                bool ins = false;
                for (size_t k = body_lb; k < clean.size(); ++k) {
                    char bc = clean[k];
                    if (bc == '"' && (k == 0 || clean[k - 1] != '\\')) ins = !ins;
                    if (ins) continue;
                    if (bc == '{') cd++;
                    else if (bc == '}' && --cd == 0) { body_end = k; break; }
                }
            }
            if (body_end == std::string::npos || body_end <= body_lb) break;

            ParsedMilFunc fn;
            fn.name = raw_name;
            fn.sig_params = clean.substr(sig_lp + 1u, sig_rp - sig_lp - 1u);
            fn.func_attrs = std::move(func_attrs);
            fn.body = clean.substr(body_lb + 1u, body_end - body_lb - 1u);

            size_t stmt_end = body_end + 1u;
            size_t arrow = clean.find("->", sig_rp);
            size_t next_semi = clean.find(';', body_end + 1u);
            size_t after_arrow = clean.find("->", body_end + 1u);
            if (after_arrow != std::string::npos && (next_semi == std::string::npos || after_arrow < next_semi)) {
                size_t lp = clean.find('(', after_arrow);
                size_t rp = (lp != std::string::npos) ? clean.find(')', lp) : std::string::npos;
                if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
                    for (const auto &rn : split_top_level(clean.substr(lp + 1u, rp - lp - 1u), ',')) {
                        if (!rn.empty()) fn.return_names.push_back(rn);
                    }
                    stmt_end = (next_semi != std::string::npos && next_semi > rp) ? next_semi : rp;
                }
            } else {
                size_t inner_arrow = fn.body.rfind("->");
                if (inner_arrow != std::string::npos) {
                    size_t lp = fn.body.find('(', inner_arrow);
                    size_t rp = (lp != std::string::npos) ? fn.body.find(')', lp) : std::string::npos;
                    if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
                        for (const auto &rn : split_top_level(fn.body.substr(lp + 1u, rp - lp - 1u), ',')) {
                            if (!rn.empty()) fn.return_names.push_back(rn);
                        }
                    }
                } else if (arrow != std::string::npos && arrow < body_lb) {
                    size_t lp = clean.find('(', arrow);
                    size_t rp = (lp != std::string::npos) ? clean.find(')', lp) : std::string::npos;
                    if (lp != std::string::npos && rp != std::string::npos && rp < body_lb) {
                        for (const auto &rn : split_top_level(clean.substr(lp + 1u, rp - lp - 1u), ',')) {
                            size_t sp = rn.rfind(' ');
                            std::string tok = (sp != std::string::npos) ? rn.substr(sp + 1u) : rn;
                            if (!tok.empty()) fn.return_names.push_back(trim(tok));
                        }
                    }
                }
            }
            funcs.push_back(std::move(fn));
            i = stmt_end;
        }
    }
    return funcs;
}

static bool compile_mil_func_to_proc(const ParsedMilFunc &fn,
                                     const ShapeDict &flex_shape_map,
                                     const std::string &base_path,
                                     bool is_e5_ane_mil,
                                     WtDedupState &wt_dedup,
                                     SubProc &out_proc,
                                     std::string &fail_reason) {
    if (fn.return_names.empty()) { fail_reason = "no return names"; return false; }
    /* Debug: X1E_ANE_DBG_RET=<var> makes that intermediate tensor the only output (layer bisection
     * against the CPU reference, which honours the same variable). */
    std::vector<std::string> return_names = fn.return_names;
    if (const char *dr = getenv("X1E_ANE_DBG_RET")) { if (*dr) return_names = { std::string(dr) }; }
    const std::string &body = fn.body;

    std::unordered_map<std::string, MilTensor> symtab;
    /* Parse func inputs */
    for (const auto &param : split_top_level(fn.sig_params, ',')) {
        size_t sp = param.rfind(' ');
        if (sp == std::string::npos) continue;
        std::string ty = trim(param.substr(0, sp));
        std::string nm = trim(param.substr(sp + 1));
        MilTensor mt;
        mt.name = nm;
        mt.is_input = true;
        parse_tensor_type(ty, mt.dtype, mt.shape, &mt.strides);
        bool has_dyn = (ty.find('?') != std::string::npos);
        for (uint32_t dim : mt.shape) if (dim == 0u) has_dyn = true;
        if (has_dyn) {
            auto it_fs = flex_shape_map.find(nm);
            if (it_fs != flex_shape_map.end() && it_fs->second.size() == mt.shape.size()) {
                mt.shape = it_fs->second;
            }
        }
        for (uint32_t dim : mt.shape) {
            if (dim == 0u) {
                fail_reason = "dynamic shape unsupported";
                return false;
            }
        }

        std::vector<uint32_t> phys_shape = mt.shape;
        uint32_t phys_elms = tensor_elms(mt.shape);
        RuntimeTensorDesc rd;
        rd.name = nm;
        if (mt.dtype == "pixel_buffer_bgra8") {
            rd.dtype = "pixel_buffer_bgra8";
            rd.shape = mt.shape;
            rd.elms = phys_elms * 4u;
            rd.byte_off = 0u;
            rd.byte_size = rd.elms;
        } else {
            compute_strided_buf_shape(mt.shape, mt.strides, phys_shape, phys_elms);
            if (phys_shape != mt.shape) mt.buf_shape = phys_shape;
            rd.dtype = mt.dtype.empty() ? "fp16" : mt.dtype;
            rd.shape = phys_shape;
            rd.elms = phys_elms;
            rd.byte_off = 0u;
            rd.byte_size = rd.elms * 2u;
        }
        symtab[nm] = mt;
        out_proc.total_in_bytes += (rd.byte_size + 127u) & ~127u;
        out_proc.inputs.push_back(rd);
    }

    auto parse_inline_const_expr = [&](const std::string &expr, const std::string &name,
                                       std::string dt, std::vector<uint32_t> sh, MilTensor &mt) -> bool {
        std::string vraw = trim(expr);
        if (dt.empty()) {
            size_t lp_e = vraw.find('(');
            if (lp_e == std::string::npos) return false;
            if (!parse_tensor_type(vraw.substr(0, lp_e), dt, sh)) return false;
        }
        mt.name = name;
        mt.dtype = dt;
        mt.shape = sh;
        mt.is_const = true;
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
            return load_blobfile_weights(base_path, off, tensor_elms(sh), dt, mt.const_f32, &mt.const_i64, blob_path);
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
            mt.str_val = unquote(vraw);
        } else {
            parse_numeric_list(vraw, mt.const_f32, mt.const_i64);
        }
        return true;
    };

    auto resolve_const_tensor = [&](const std::string &arg_expr, MilTensor &out_mt) -> bool {
        if (arg_expr.empty()) return false;
        auto it = symtab.find(arg_expr);
        if (it != symtab.end() && it->second.is_const) { out_mt = it->second; return true; }
        return parse_inline_const_expr(arg_expr, arg_expr, "", {}, out_mt);
    };

    /* Split body statements by top-level `;` */
    std::vector<MilCall> calls;
    for (const auto &raw_stmt : split_top_level(body, ';')) {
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
        if (lhs.size() >= 2 && lhs.front() == '(' && lhs.back() == ')') lhs = trim(lhs.substr(1, lhs.size() - 2));
        auto lhs_parts = split_top_level(lhs, ',');
        std::vector<MilOutSpec> lhs_specs;
        for (const auto &lp_item : lhs_parts) {
            size_t sp = lp_item.rfind(' ');
            if (sp == std::string::npos) continue;
            std::string ot_ty = trim(lp_item.substr(0, sp));
            std::string ot_nm = trim(lp_item.substr(sp + 1));
            std::string ot_dt;
            std::vector<uint32_t> ot_sh;
            std::vector<uint32_t> ot_st;
            if (!parse_tensor_type(ot_ty, ot_dt, ot_sh, &ot_st)) continue;
            lhs_specs.push_back({ ot_nm, ot_dt, ot_sh, ot_st });
        }
        if (lhs_specs.empty()) continue;
        std::string out_dt = lhs_specs[0].dtype;
        std::vector<uint32_t> out_sh = lhs_specs[0].shape;
        std::vector<uint32_t> out_st = lhs_specs[0].strides;
        std::string out_nm = lhs_specs[0].name;

        /* Handle inline const() with attribute block `[val = ...]` */
        bool is_plain_const = (rhs.rfind("const", 0) == 0 &&
                               (rhs.size() == 5 || rhs[5] == '(' || rhs[5] == '[' || isspace((unsigned char)rhs[5])));
        if (is_plain_const) {
            MilTensor mt;
            size_t lb = rhs.find('[');
            size_t rb = rhs.rfind(']');
            std::string attrs = (lb != std::string::npos && rb != std::string::npos) ? rhs.substr(lb + 1, rb - lb - 1) : "";
            std::string vraw;
            for (const auto &akv : split_top_level(attrs, ',')) {
                size_t aeq = akv.find('=');
                if (aeq != std::string::npos && trim(akv.substr(0, aeq)) == "val") {
                    vraw = trim(akv.substr(aeq + 1));
                    break;
                }
            }
            if (!parse_inline_const_expr(vraw, out_nm, out_dt, out_sh, mt)) {
                fail_reason = "const load failed for " + out_nm;
                return false;
            }
            symtab[out_nm] = mt;
            continue;
        }

        /* Regular op call: op_name(arg1=val1, ...)[name = string("..."), ...] */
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
        mc.out_name = out_nm;
        mc.out_dtype = out_dt;
        mc.out_shape = out_sh;
        mc.out_strides = out_st;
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
                    std::string syn = "__inl_" + std::to_string(calls.size()) + "_" + k;
                    MilTensor imt;
                    if (parse_inline_const_expr(v, syn, "", {}, imt)) {
                        symtab[syn] = std::move(imt);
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
                            std::string syn = "__inl_" + std::to_string(calls.size()) + "_" + k + "_" + std::to_string(eidx);
                            MilTensor imt;
                            if (parse_inline_const_expr(ev, syn, "", {}, imt)) {
                                symtab[syn] = std::move(imt);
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
        /* Real system constexpr_* ops place parameters inside trailing [...] attribute block */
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
        for (const auto &ls : lhs_specs) {
            MilTensor ot;
            ot.name = ls.name;
            ot.dtype = ls.dtype;
            ot.shape = ls.shape;
            ot.strides = ls.strides;
            symtab[ls.name] = ot;
        }
        calls.push_back(mc);
    }

    if (calls.empty()) { fail_reason = "no MIL compute ops"; return false; }

    /* Track consumer counts for safe Conv+BN / Conv+Act / MatMul+Act fusion */
    std::unordered_map<std::string, size_t> producer_idx;
    for (size_t i = 0; i < calls.size(); ++i) {
        producer_idx[calls[i].out_name] = i;
        for (const auto &eo : calls[i].extra_outs) producer_idx[eo.name] = i;
    }
    for (size_t i = 0; i < calls.size(); ++i) {
        for (const auto &kv : calls[i].args) {
            auto it = producer_idx.find(kv.second);
            if (it != producer_idx.end()) calls[it->second].use_count++;
        }
    }
    for (const auto &rn : return_names) {
        auto it = producer_idx.find(rn);
        if (it != producer_idx.end()) calls[it->second].use_count++;
    }

    if (!graph_io_fits(out_proc.inputs.size(), return_names.size())) {
        fail_reason = "EXEC_GRAPH exceeds 16 arguments";
        return false;
    }

    auto get_arg = [&](const MilCall &c, const char *key) -> std::string {
        for (const auto &kv : c.args) if (kv.first == key) return kv.second;
        return "";
    };

    /* Compute last consumer index and total use count per tensor name */
    std::unordered_map<std::string, int> last_use;
    std::unordered_map<std::string, int> total_uses;
    for (size_t i = 0; i < calls.size(); ++i) {
        for (const auto &kv : calls[i].args) {
            if (calls[i].op_name == "concat" && kv.first == "values") {
                std::string vs = kv.second;
                if (vs.size() >= 2 && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
                for (const auto &pt : split_top_level(vs, ',')) {
                    last_use[pt] = std::max(last_use[pt], (int)i);
                    total_uses[pt]++;
                }
            } else {
                last_use[kv.second] = std::max(last_use[kv.second], (int)i);
                total_uses[kv.second]++;
            }
        }
    }
    std::unordered_map<std::string, bool> return_set;
    for (const auto &rn : return_names) {
        last_use[rn] = 0x3FFFFFFF;
        total_uses[rn]++;
        return_set[rn] = true;
    }

    auto sh_ok = [](const std::vector<uint32_t> &s) {
        if (s.empty()) return false;
        for (uint32_t d : s) if (d == 0u || d == 0xFFFFFFFFu) return false;
        return true;
    };

    struct ConcatChildPlan {
        std::string cat_out;
        std::vector<uint32_t> cat_shape;
        uint32_t sub_off_bytes = 0u;
        int cat_lu = 0;
    };
    std::unordered_map<std::string, ConcatChildPlan> pending_cat_child;
    std::unordered_map<std::string, uint16_t> cat_parent_tid;
    if (getenv("X1E_NO_CONCAT_ZEROCOPY") == nullptr) {
        auto is_direct_writer = [](const std::string &opn) {
            return opn == "conv" || opn == "upsample_bilinear" || opn == "upsample_nearest_neighbor" ||
                   opn == "add" || opn == "sub" || opn == "mul" || opn == "maximum" || opn == "minimum" ||
                   opn == "relu" || opn == "relu6" || opn == "clamped_relu" || opn == "silu" ||
                   opn == "swish" || opn == "gelu" || opn == "sigmoid" || opn == "tanh" ||
                   opn == "hard_swish" || opn == "hardswish" || opn == "exp" ||
                   opn == "max_pool" || opn == "avg_pool" || opn == "global_max_pool" || opn == "global_avg_pool" ||
                   opn == "reduce_sum" || opn == "reduce_mean" || opn == "reduce_max" ||
                   opn == "layer_norm" || opn == "softmax" || opn == "pad";
        };
        for (size_t i = 0; i < calls.size(); ++i) {
            const auto &c = calls[i];
            if (c.op_name != "concat" || return_set.count(c.out_name)) continue;
            if (c.out_shape.size() > 4 || !sh_ok(c.out_shape)) continue;
            if (symtab.count(c.out_name) && !symtab[c.out_name].dtype.empty() && symtab[c.out_name].dtype != "fp16") continue;
            std::string vs = get_arg(c, "values");
            if (vs.size() >= 2 && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
            auto parts = split_top_level(vs, ',');
            if (parts.empty() || parts.size() > 4) continue;
            int64_t axis = 1;
            if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                axis = symtab[get_arg(c, "axis")].const_i64[0];
            if (axis < 0) axis += (int64_t)c.out_shape.size();
            if (axis < 0 || (size_t)axis >= c.out_shape.size()) continue;
            uint32_t outer = 1u, inner = 1u;
            for (int64_t k = 0; k < axis; ++k) outer *= c.out_shape[(size_t)k];
            for (int64_t k = axis + 1; k < (int64_t)c.out_shape.size(); ++k) inner *= c.out_shape[(size_t)k];
            if (outer != 1u || inner == 0u) continue;
            uint32_t c_off = 0u;
            for (const auto &pt : parts) {
                if (!symtab.count(pt) || (size_t)axis >= symtab[pt].shape.size()) { c_off = 0u; break; }
                const auto &psh = symtab[pt].shape;
                uint32_t ck = psh[(size_t)axis];
                auto pit = producer_idx.find(pt);
                if (!symtab[pt].is_const && !return_set.count(pt) && total_uses[pt] == 1 &&
                    sh_ok(psh) && !pending_cat_child.count(pt) &&
                    pit != producer_idx.end() && is_direct_writer(calls[pit->second].op_name)) {
                    int clu = last_use.count(c.out_name) ? last_use[c.out_name] : (int)i;
                    pending_cat_child[pt] = { c.out_name, c.out_shape, c_off * inner * 2u, clu };
                }
                c_off += ck;
            }
        }
    }

    /* Compile lowered EXEC_GRAPH tensors and ops
     * External buffer ABI: ext_idx 1=weights, 2=ext_scratch, 3..3+in-1=inputs, 3+in..3+in+out-1=outputs */
    std::vector<x1e_npu_graph_tensor_t> g_tensors;
    std::vector<x1e_npu_graph_op_t> g_ops;
    std::unordered_map<std::string, uint16_t> tid_map;

    auto append_wt_f16 = [&](const std::vector<float> &vals, uint32_t dims4[4], uint16_t dtype_code) -> uint16_t {
        uint32_t bytes = (uint32_t)vals.size() * 2u;
        std::vector<uint16_t> tmp(vals.size());
        for (size_t i = 0; i < vals.size(); ++i) tmp[i] = f32_to_f16_bits(vals[i]);
        uint32_t off = wt_dedup.intern_raw(tmp.data(), bytes);

        x1e_npu_graph_tensor_t t = {};
        t.loc = X1E_NPU_TLOC_EXT_BUF;
        t.dtype = dtype_code;
        t.ext_idx = 1u;
        t.byte_offset = off;
        t.byte_size = bytes;
        for (int i = 0; i < 4; ++i) t.dims[i] = dims4[i];
        uint16_t tid = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        return tid;
    };

    /* Register runtime inputs in g_tensors (each input gets its own ext_idx = 3 + i, offset = 0) */
    for (size_t ri_idx = 0; ri_idx < out_proc.inputs.size(); ++ri_idx) {
        const auto &ri = out_proc.inputs[ri_idx];
        x1e_npu_graph_tensor_t t = {};
        t.loc = X1E_NPU_TLOC_EXT_BUF;
        t.dtype = (ri.dtype == "pixel_buffer_bgra8") ? X1E_NPU_DTYPE_UINT8 : X1E_NPU_DTYPE_FP16;
        t.ext_idx = (uint32_t)(3u + ri_idx);
        t.byte_offset = 0u;
        t.byte_size = ri.byte_size;
        auto d4 = normalize_dims4(ri.shape);
        for (int i = 0; i < 4; ++i) t.dims[i] = d4[i];
        tid_map[ri.name] = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
    }

    uint32_t max_batch = 1u;
    for (const auto &gt : g_tensors) {
        if (gt.dims[0] > max_batch) max_batch = gt.dims[0];
    }
    /* Lifetime-reusing allocator: VTCM Arena up to 6.0 MB for batch=1 models (cr_td/SceneNet),
     * 5.0 MB for batch>1 models (cr_rec leaves ~3 MB scratch for exec_graph), override via X1E_VTCM_ARENA_KB. */
    uint32_t vtcm_arena_limit = (max_batch > 1u) ? (5120u * 1024u) : (6144u * 1024u);
    if (const char *akb = getenv("X1E_VTCM_ARENA_KB")) {
        uint32_t v = (uint32_t)atoi(akb);
        if (v >= 512u && v <= 6912u) vtcm_arena_limit = v * 1024u;
    }
    uint32_t vtcm_cursor = 0u;
    uint32_t ext_scratch_cursor = 0u;
    struct FreeBlock { uint32_t off; uint32_t size; };
    struct ActiveInterm { bool in_vtcm; uint32_t off; uint32_t size; int last_use; };
    std::vector<FreeBlock> vtcm_free, scratch_free;
    std::unordered_map<uint16_t, ActiveInterm> active_interms;

    auto free_pool_push = [](std::vector<FreeBlock> &pool, uint32_t off, uint32_t sz) {
        if (sz == 0u) return;
        pool.push_back({off, sz});
        std::sort(pool.begin(), pool.end(), [](const FreeBlock &a, const FreeBlock &b) { return a.off < b.off; });
        size_t wr = 0;
        for (size_t i = 0; i < pool.size(); ++i) {
            if (wr > 0 && pool[wr - 1].off + pool[wr - 1].size == pool[i].off) {
                pool[wr - 1].size += pool[i].size;
            } else {
                pool[wr++] = pool[i];
            }
        }
        pool.resize(wr);
    };
    auto free_pool_pop = [](std::vector<FreeBlock> &pool, uint32_t need, uint32_t &out_off) -> bool {
        int best = -1;
        for (size_t i = 0; i < pool.size(); ++i) {
            if (pool[i].size >= need && (best < 0 || pool[i].size < pool[(size_t)best].size)) best = (int)i;
        }
        if (best < 0) return false;
        out_off = pool[(size_t)best].off;
        if (pool[(size_t)best].size > need) {
            pool[(size_t)best].off += need;
            pool[(size_t)best].size -= need;
        } else {
            pool.erase(pool.begin() + best);
        }
        return true;
    };

    std::unordered_map<uint16_t, uint16_t> alloc_root;
    auto alloc_raw_interm = [&](const std::string &name, const std::vector<uint32_t> &sh, int force_lu, bool bind_name) -> uint16_t {
        uint32_t bytes = tensor_elms(sh) * 2u;
        uint32_t aligned = (bytes + 127u) & ~127u;
        x1e_npu_graph_tensor_t t = {};
        t.dtype = X1E_NPU_DTYPE_FP16;
        t.byte_size = bytes;
        auto d4 = normalize_dims4(sh);
        for (int i = 0; i < 4; ++i) t.dims[i] = d4[i];

        bool in_vtcm = false;
        uint32_t boff = 0u;
        const bool allow_reuse = (getenv("X1E_ANE_NO_REUSE") == nullptr);
        if (allow_reuse && free_pool_pop(vtcm_free, aligned, boff)) {
            in_vtcm = true;
        } else if (vtcm_cursor + aligned <= vtcm_arena_limit) {
            in_vtcm = true;
            boff = vtcm_cursor;
            vtcm_cursor += aligned;
        } else if (allow_reuse && free_pool_pop(scratch_free, aligned, boff)) {
            in_vtcm = false;
        } else {
            in_vtcm = false;
            boff = ext_scratch_cursor;
            ext_scratch_cursor += aligned;
            if (ext_scratch_cursor > out_proc.total_ext_scratch_bytes) out_proc.total_ext_scratch_bytes = ext_scratch_cursor;
        }
        if (in_vtcm) {
            t.loc = X1E_NPU_TLOC_VTCM_ARENA;
            t.byte_offset = boff;
        } else {
            t.loc = X1E_NPU_TLOC_EXT_BUF;
            t.ext_idx = 2u;
            t.byte_offset = boff;
        }
        uint16_t tid = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        if (bind_name) tid_map[name] = tid;
        alloc_root[tid] = tid;
        int lu = (force_lu >= 0) ? force_lu : (last_use.count(name) ? last_use[name] : 0);
        active_interms[tid] = { in_vtcm, boff, aligned, lu };
        return tid;
    };
    auto alloc_interm = [&](const std::string &name, const std::vector<uint32_t> &sh, int force_lu = -1) -> uint16_t {
        if (force_lu < 0 && pending_cat_child.count(name)) {
            const auto &cp = pending_cat_child[name];
            uint32_t cbytes = tensor_elms(sh) * 2u;
            uint16_t ptid = 0u;
            if (!cat_parent_tid.count(cp.cat_out)) {
                ptid = alloc_raw_interm(cp.cat_out, cp.cat_shape, cp.cat_lu, false);
                cat_parent_tid[cp.cat_out] = ptid;
            } else {
                ptid = cat_parent_tid[cp.cat_out];
            }
            if ((uint64_t)cp.sub_off_bytes + cbytes <= g_tensors[ptid].byte_size) {
                x1e_npu_graph_tensor_t vt = g_tensors[ptid];
                vt.byte_offset += cp.sub_off_bytes;
                vt.byte_size = cbytes;
                auto d4 = normalize_dims4(sh);
                for (int i = 0; i < 4; ++i) vt.dims[i] = d4[i];
                uint16_t sub_tid = (uint16_t)g_tensors.size();
                g_tensors.push_back(vt);
                alloc_root[sub_tid] = ptid;
                tid_map[name] = sub_tid;
                return sub_tid;
            }
        }
        return alloc_raw_interm(name, sh, force_lu, true);
    };

    auto bind_alias = [&](const std::string &name, uint16_t tid, const std::vector<uint32_t> *new_sh = nullptr) {
        uint16_t root = alloc_root.count(tid) ? alloc_root[tid] : tid;
        uint16_t use_tid = tid;
        if (new_sh) {
            auto nd4 = normalize_dims4(*new_sh);
            const auto &cur = g_tensors[tid];
            if (cur.dims[0] != nd4[0] || cur.dims[1] != nd4[1] || cur.dims[2] != nd4[2] || cur.dims[3] != nd4[3]) {
                x1e_npu_graph_tensor_t vt = cur;
                for (int k = 0; k < 4; ++k) vt.dims[k] = nd4[k];
                use_tid = (uint16_t)g_tensors.size();
                g_tensors.push_back(vt);
                alloc_root[use_tid] = root;
            }
        }
        tid_map[name] = use_tid;
        auto it_a = active_interms.find(root);
        if (it_a != active_interms.end()) {
            int lu = last_use.count(name) ? last_use[name] : 0;
            if (lu > it_a->second.last_use) it_a->second.last_use = lu;
        }
    };

    auto reclaim_interms_at = [&](int step) {
        for (auto it = active_interms.begin(); it != active_interms.end(); ) {
            if (it->second.last_use <= step) {
                free_pool_push(it->second.in_vtcm ? vtcm_free : scratch_free, it->second.off, it->second.size);
                it = active_interms.erase(it);
            } else {
                ++it;
            }
        }
    };

    for (size_t ri_idx = 0; ri_idx < out_proc.inputs.size(); ++ri_idx) {
        auto &ri = out_proc.inputs[ri_idx];
        const uint32_t in_lw = (ri.shape.size() >= 2u) ? ri.shape.back() : 0u;
        const uint32_t in_rows = (in_lw > 0u) ? (ri.elms / in_lw) : 0u;
        if (ri.dtype != "pixel_buffer_bgra8" && in_rows > 1u && in_lw > 0u && ((in_lw * 2u) % 64u) != 0u) {
            ri.dsp_handles_bpr64 = true;
            uint16_t ext_tid = tid_map[ri.name];
            uint16_t compact_tid = alloc_interm(ri.name, ri.shape);
            x1e_npu_graph_op_t ucopy = {};
            ucopy.opcode = X1E_NPU_GOP_RESHAPE_CPY;
            ucopy.flags = X1E_NPU_CPY_FLAG_BPR64_UNPACK;
            ucopy.n_inputs = 1u;
            ucopy.in[0] = ext_tid;
            ucopy.out = compact_tid;
            ucopy.p[0] = in_rows;
            ucopy.p[1] = in_lw * 2u;
            ucopy.p[2] = ((in_lw * 2u) + 63u) & ~63u;
            g_ops.push_back(ucopy);
        }
    }

    auto append_wt_i32 = [&](const std::vector<int64_t> &vals, uint32_t dims4[4]) -> uint16_t {
        uint32_t bytes = (uint32_t)vals.size() * 4u;
        std::vector<int32_t> tmp(vals.size());
        for (size_t i = 0; i < vals.size(); ++i) tmp[i] = (int32_t)vals[i];
        uint32_t off = wt_dedup.intern_raw(tmp.data(), bytes);

        x1e_npu_graph_tensor_t t = {};
        t.loc = X1E_NPU_TLOC_EXT_BUF;
        t.dtype = X1E_NPU_DTYPE_INT32;
        t.ext_idx = 1u;
        t.byte_offset = off;
        t.byte_size = bytes;
        for (int i = 0; i < 4; ++i) t.dims[i] = dims4[i];
        uint16_t tid = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        return tid;
    };

    auto get_or_upload_const = [&](const std::string &nm) -> int {
        auto it_t = tid_map.find(nm);
        if (it_t != tid_map.end()) return (int)it_t->second;
        auto it_s = symtab.find(nm);
        if (it_s == symtab.end() || !it_s->second.is_const) return -1;
        auto d4 = normalize_dims4(it_s->second.shape);
        std::vector<float> vals = it_s->second.const_f32;
        if (vals.empty() && !it_s->second.const_i64.empty()) {
            vals.resize(it_s->second.const_i64.size());
            for (size_t i = 0; i < vals.size(); ++i) vals[i] = (float)it_s->second.const_i64[i];
        }
        if (vals.empty()) return -1;
        uint16_t tid = append_wt_f16(vals, d4.data(), X1E_NPU_DTYPE_FP16);
        tid_map[nm] = tid;
        return (int)tid;
    };

    auto get_or_upload_const_i32 = [&](const std::string &nm) -> int {
        auto it_t = tid_map.find(nm);
        if (it_t != tid_map.end()) return (int)it_t->second;
        auto it_s = symtab.find(nm);
        if (it_s == symtab.end() || !it_s->second.is_const) return -1;
        auto d4 = normalize_dims4(it_s->second.shape);
        std::vector<int64_t> iv = it_s->second.const_i64;
        if (iv.empty() && !it_s->second.const_f32.empty()) {
            iv.resize(it_s->second.const_f32.size());
            for (size_t i = 0; i < iv.size(); ++i) iv[i] = (int64_t)llroundf(it_s->second.const_f32[i]);
        }
        if (iv.empty()) return -1;
        uint16_t tid = append_wt_i32(iv, d4.data());
        tid_map[nm] = tid;
        return (int)tid;
    };

    auto map_act_code = [](const std::string &opn) -> uint8_t {
        if (opn == "relu") return X1E_NPU_ACT_RELU;
        if (opn == "relu6" || opn == "clamped_relu") return X1E_NPU_ACT_RELU6;
        if (opn == "silu" || opn == "swish") return X1E_NPU_ACT_SILU;
        if (opn == "gelu") return X1E_NPU_ACT_GELU;
        if (opn == "sigmoid") return X1E_NPU_ACT_SIGMOID;
        if (opn == "tanh") return X1E_NPU_ACT_TANH;
        if (opn == "hard_swish" || opn == "hardswish") return X1E_NPU_ACT_HARDSWISH;
        if (opn == "exp") return X1E_NPU_ACT_EXP;
        return X1E_NPU_ACT_NONE;
    };

    auto has_unknown_dim = [](const std::vector<uint32_t> &sh) -> bool {
        for (uint32_t d : sh) if (d == 0u) return true;
        return false;
    };

    std::unordered_map<std::string, uint16_t> out_alias_final;
    for (size_t ci = 0; ci < calls.size(); ++ci) {
        if (calls[ci].eliminated) { reclaim_interms_at((int)ci); continue; }
        MilCall &c = calls[ci];

        /* 1. Compile-time shape() folding -> int32 1D constant */
        if (c.op_name == "shape") {
            std::string xn = get_arg(c, "x");
            auto it_x = symtab.find(xn);
            if (it_x == symtab.end() || has_unknown_dim(it_x->second.shape)) {
                fail_reason = "shape() missing static input";
                return false;
            }
            MilTensor &om = symtab[c.out_name];
            om.is_const = true;
            om.dtype = "int32";
            om.shape = { (uint32_t)it_x->second.shape.size() };
            om.const_i64.clear();
            om.const_f32.clear();
            for (uint32_t d : it_x->second.shape) {
                om.const_i64.push_back((int64_t)d);
                om.const_f32.push_back((float)d);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        /* 2. Compile-time constant folding for cast / gather / concat / reshape / squeeze / expand_dims */
        if ((c.op_name == "cast" || c.op_name == "identity" || c.op_name == "reshape" ||
             c.op_name == "squeeze" || c.op_name == "expand_dims") &&
            symtab.count(get_arg(c, "x")) && symtab[get_arg(c, "x")].is_const) {
            const MilTensor &xm = symtab[get_arg(c, "x")];
            MilTensor &om = symtab[c.out_name];
            om.is_const = true;
            om.const_i64 = xm.const_i64;
            om.const_f32 = xm.const_f32;
            om.str_val = xm.str_val;
            if (c.op_name == "reshape" && symtab.count(get_arg(c, "shape"))) {
                std::vector<uint32_t> nsh;
                int neg_idx = -1;
                uint64_t known = 1ULL;
                const auto &sv = symtab[get_arg(c, "shape")].const_i64;
                for (size_t k = 0; k < sv.size(); ++k) {
                    if (sv[k] < 0) { neg_idx = (int)k; nsh.push_back(1u); }
                    else { uint32_t dv = (uint32_t)sv[k]; nsh.push_back(dv); known *= dv; }
                }
                if (neg_idx >= 0 && known > 0) nsh[(size_t)neg_idx] = (uint32_t)(tensor_elms(xm.shape) / known);
                om.shape = nsh;
            } else {
                om.shape = has_unknown_dim(c.out_shape) ? xm.shape : c.out_shape;
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "gather") {
            std::string xn = get_arg(c, "x"), idxn = get_arg(c, "indices");
            if (symtab.count(xn) && symtab[xn].is_const && symtab.count(idxn) && symtab[idxn].is_const) {
                const auto &xm = symtab[xn];
                const auto &im = symtab[idxn];
                int64_t ax = 0, bd = 0;
                if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                    ax = symtab[get_arg(c, "axis")].const_i64[0];
                if (ax < 0) ax += (int64_t)xm.shape.size();
                if (symtab.count(get_arg(c, "batch_dims")) && !symtab[get_arg(c, "batch_dims")].const_i64.empty())
                    bd = symtab[get_arg(c, "batch_dims")].const_i64[0];
                uint32_t batch = 1u, outer = 1u, axis_dim = (ax >= 0 && (size_t)ax < xm.shape.size()) ? xm.shape[(size_t)ax] : 1u, inner = 1u;
                for (int64_t k = 0; k < bd && k < (int64_t)xm.shape.size(); ++k) batch *= xm.shape[(size_t)k];
                for (int64_t k = bd; k < ax && k < (int64_t)xm.shape.size(); ++k) outer *= xm.shape[(size_t)k];
                for (size_t k = (size_t)ax + 1; k < xm.shape.size(); ++k) inner *= xm.shape[k];
                uint32_t K = im.const_i64.empty() ? (uint32_t)im.const_f32.size() : (uint32_t)im.const_i64.size();
                K = batch ? (K / batch) : K;
                MilTensor &om = symtab[c.out_name];
                om.is_const = true;
                om.const_i64.clear();
                om.const_f32.clear();
                for (uint32_t b = 0u; b < batch; ++b) {
                    for (uint32_t o = 0u; o < outer; ++o) {
                        for (uint32_t k = 0u; k < K; ++k) {
                            int64_t iv = !im.const_i64.empty() ? im.const_i64[b * K + k] : (int64_t)llroundf(im.const_f32[b * K + k]);
                            if (iv < 0) iv += axis_dim;
                            if (iv < 0) iv = 0;
                            if ((uint64_t)iv >= axis_dim) iv = (int64_t)axis_dim - 1;
                            size_t sb = ((size_t)(b * outer + o) * axis_dim + (size_t)iv) * inner;
                            for (uint32_t i = 0u; i < inner; ++i) {
                                om.const_i64.push_back((sb + i < xm.const_i64.size()) ? xm.const_i64[sb + i] : 0);
                                om.const_f32.push_back((sb + i < xm.const_f32.size()) ? xm.const_f32[sb + i] : 0.0f);
                            }
                        }
                    }
                }
                std::vector<uint32_t> nsh;
                for (int64_t k = 0; k < ax && k < (int64_t)xm.shape.size(); ++k) nsh.push_back(xm.shape[(size_t)k]);
                for (size_t k = (size_t)bd; k < im.shape.size(); ++k) nsh.push_back(im.shape[k]);
                for (size_t k = (size_t)ax + 1; k < xm.shape.size(); ++k) nsh.push_back(xm.shape[k]);
                om.shape = nsh;
                reclaim_interms_at((int)ci);
                continue;
            }
        }

        if (c.op_name == "concat") {
            std::string vs = get_arg(c, "values");
            if (!vs.empty() && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
            auto parts = split_top_level(vs, ',');
            bool all_const = !parts.empty();
            for (const auto &pt : parts) {
                if (!symtab.count(pt) || !symtab[pt].is_const) { all_const = false; break; }
            }
            if (all_const) {
                int64_t ax = 0;
                if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                    ax = symtab[get_arg(c, "axis")].const_i64[0];
                bool scalar_1d = true;
                for (const auto &pt : parts) if (!symtab[pt].shape.empty()) { scalar_1d = false; break; }
                MilTensor &om = symtab[c.out_name];
                om.is_const = true;
                om.const_i64.clear();
                om.const_f32.clear();
                if (scalar_1d || parts[0].empty() || symtab[parts[0]].shape.size() <= 1) {
                    for (const auto &pt : parts) {
                        const auto &pm = symtab[pt];
                        for (size_t i = 0; i < std::max(pm.const_i64.size(), pm.const_f32.size()); ++i) {
                            om.const_i64.push_back(i < pm.const_i64.size() ? pm.const_i64[i] : (int64_t)llroundf(pm.const_f32[i]));
                            om.const_f32.push_back(i < pm.const_f32.size() ? pm.const_f32[i] : (float)pm.const_i64[i]);
                        }
                    }
                    om.shape = { (uint32_t)om.const_i64.size() };
                } else {
                    std::vector<uint32_t> nsh = symtab[parts[0]].shape;
                    if (ax < 0) ax += (int64_t)nsh.size();
                    uint32_t sum_ax = 0u;
                    for (const auto &pt : parts) sum_ax += symtab[pt].shape[(size_t)ax];
                    nsh[(size_t)ax] = sum_ax;
                    uint32_t outer = 1u, inner = 1u;
                    for (int64_t k = 0; k < ax; ++k) outer *= nsh[(size_t)k];
                    for (size_t k = (size_t)ax + 1; k < nsh.size(); ++k) inner *= nsh[k];
                    size_t tot = (size_t)outer * sum_ax * inner;
                    om.const_i64.resize(tot, 0);
                    om.const_f32.resize(tot, 0.0f);
                    uint32_t c_off = 0u;
                    for (const auto &pt : parts) {
                        const auto &pm = symtab[pt];
                        uint32_t ck = pm.shape[(size_t)ax];
                        for (uint32_t o = 0u; o < outer; ++o) {
                            for (uint32_t x = 0u; x < ck * inner; ++x) {
                                size_t si = (size_t)o * ck * inner + x;
                                size_t di = (size_t)(o * sum_ax + c_off) * inner + x;
                                om.const_i64[di] = si < pm.const_i64.size() ? pm.const_i64[si] : 0;
                                om.const_f32[di] = si < pm.const_f32.size() ? pm.const_f32[si] : 0.0f;
                            }
                        }
                        c_off += ck;
                    }
                    om.shape = nsh;
                }
                reclaim_interms_at((int)ci);
                continue;
            }
        }

        /* 3. Static output shape inference when c.out_shape contains unknown dims (0u from `?`) */
        if (has_unknown_dim(c.out_shape)) {
            std::vector<uint32_t> inf;
            if (c.op_name == "conv") {
                std::string xn = get_arg(c, "x"), wn = get_arg(c, "weight");
                if (symtab.count(xn) && symtab.count(wn)) {
                    const auto &xsh = symtab[xn].shape;
                    const auto &wsh = symtab[wn].shape;
                    const bool is_1d = (wsh.size() == 3);
                    uint32_t Co = wsh[0], KH = is_1d ? 1u : wsh[2], KW = is_1d ? wsh[2] : wsh[3];
                    uint32_t sh = 1u, sw = 1u;
                    if (symtab.count(get_arg(c, "strides"))) {
                        const auto &sv = symtab[get_arg(c, "strides")].const_i64;
                        if (sv.size() == 1) sw = (uint32_t)sv[0];
                        else if (sv.size() >= 2) { sh = (uint32_t)sv[0]; sw = (uint32_t)sv[1]; }
                    }
                    std::string ptype = symtab.count(get_arg(c, "pad_type")) ? symtab[get_arg(c, "pad_type")].str_val : "valid";
                    uint32_t pt = 0u, pb = 0u, pl = 0u, pr = 0u;
                    if (ptype == "custom" && symtab.count(get_arg(c, "pad"))) {
                        const auto &pv = symtab[get_arg(c, "pad")].const_i64;
                        if (pv.size() == 2) { pl = (uint32_t)pv[0]; pr = (uint32_t)pv[1]; }
                        else if (pv.size() >= 4) { pt = (uint32_t)pv[0]; pb = (uint32_t)pv[1]; pl = (uint32_t)pv[2]; pr = (uint32_t)pv[3]; }
                    }
                    if (is_1d && xsh.size() == 3) {
                        uint32_t Wi = xsh[2];
                        uint32_t Wo = (ptype == "same") ? ((Wi + sw - 1u) / sw) : ((Wi + pl + pr - KW) / sw + 1u);
                        inf = { xsh[0], Co, Wo };
                    } else if (xsh.size() == 4) {
                        uint32_t Hi = xsh[2], Wi = xsh[3];
                        uint32_t Ho = (ptype == "same") ? ((Hi + sh - 1u) / sh) : ((Hi + pt + pb - KH) / sh + 1u);
                        uint32_t Wo = (ptype == "same") ? ((Wi + sw - 1u) / sw) : ((Wi + pl + pr - KW) / sw + 1u);
                        inf = { xsh[0], Co, Ho, Wo };
                    }
                }
            } else if (c.op_name == "max_pool" || c.op_name == "avg_pool") {
                std::string xn = get_arg(c, "x");
                if (symtab.count(xn)) {
                    const auto &xsh = symtab[xn].shape;
                    auto xd4 = normalize_dims4(xsh);
                    uint32_t kh = xd4[2], kw = xd4[3], sh = 1u, sw = 1u;
                    if (symtab.count(get_arg(c, "kernel_sizes"))) {
                        const auto &kv = symtab[get_arg(c, "kernel_sizes")].const_i64;
                        if (kv.size() == 1) { kh = 1u; kw = (uint32_t)kv[0]; }
                        else if (kv.size() >= 2) { kh = (uint32_t)kv[0]; kw = (uint32_t)kv[1]; }
                    }
                    if (symtab.count(get_arg(c, "strides"))) {
                        const auto &sv = symtab[get_arg(c, "strides")].const_i64;
                        if (sv.size() == 1) sw = (uint32_t)sv[0];
                        else if (sv.size() >= 2) { sh = (uint32_t)sv[0]; sw = (uint32_t)sv[1]; }
                    }
                    bool ceil_m = symtab.count(get_arg(c, "ceil_mode")) && !symtab[get_arg(c, "ceil_mode")].const_i64.empty()
                                  && symtab[get_arg(c, "ceil_mode")].const_i64[0] != 0;
                    std::string pad_t = symtab.count(get_arg(c, "pad_type")) ? symtab[get_arg(c, "pad_type")].str_val : "valid";
                    uint32_t pt = 0u, pb = 0u, pl = 0u, pr = 0u;
                    if (pad_t != "same" && symtab.count(get_arg(c, "pad"))) {
                        const auto &pv = symtab[get_arg(c, "pad")].const_i64;
                        if (pv.size() == 2) { pl = (uint32_t)pv[0]; pr = (uint32_t)pv[1]; }
                        else if (pv.size() >= 4) { pt = (uint32_t)pv[0]; pb = (uint32_t)pv[1]; pl = (uint32_t)pv[2]; pr = (uint32_t)pv[3]; }
                    }
                    uint32_t Ho, Wo;
                    if (pad_t == "same") {
                        Ho = (xd4[2] + sh - 1u) / sh;
                        Wo = (xd4[3] + sw - 1u) / sw;
                    } else if (ceil_m) {
                        Ho = (xd4[2] + pt + pb - kh + sh - 1u) / sh + 1u;
                        Wo = (xd4[3] + pl + pr - kw + sw - 1u) / sw + 1u;
                    } else {
                        Ho = (xd4[2] + pt + pb - kh) / sh + 1u;
                        Wo = (xd4[3] + pl + pr - kw) / sw + 1u;
                    }
                    if (xsh.size() == 3) inf = { xsh[0], xsh[1], Wo };
                    else if (xsh.size() == 4) inf = { xsh[0], xsh[1], Ho, Wo };
                }
            } else if (c.op_name == "transpose") {
                std::string xn = get_arg(c, "x");
                if (symtab.count(xn) && symtab.count(get_arg(c, "perm"))) {
                    const auto &xsh = symtab[xn].shape;
                    const auto &pm = symtab[get_arg(c, "perm")].const_i64;
                    if (pm.size() == xsh.size()) {
                        for (size_t k = 0; k < pm.size(); ++k) inf.push_back(xsh[(size_t)pm[k]]);
                    }
                }
            } else if (c.op_name == "reshape") {
                std::string xn = get_arg(c, "x"), sn = get_arg(c, "shape");
                if (symtab.count(xn) && symtab.count(sn) && !symtab[sn].const_i64.empty()) {
                    uint32_t elms = tensor_elms(symtab[xn].shape);
                    const auto &sv = symtab[sn].const_i64;
                    int neg_idx = -1;
                    uint64_t known = 1ULL;
                    for (size_t k = 0; k < sv.size(); ++k) {
                        if (sv[k] < 0) { neg_idx = (int)k; inf.push_back(1u); }
                        else { uint32_t dv = (uint32_t)sv[k]; inf.push_back(dv); known *= dv; }
                    }
                    if (neg_idx >= 0 && known > 0) inf[(size_t)neg_idx] = (uint32_t)(elms / known);
                }
            } else if (c.op_name == "linear") {
                std::string xn = get_arg(c, "x"), wn = get_arg(c, "weight");
                if (symtab.count(xn) && symtab.count(wn) && !symtab[xn].shape.empty() && !symtab[wn].shape.empty()) {
                    inf = symtab[xn].shape;
                    inf.back() = symtab[wn].shape[0];
                }
            } else if (c.op_name == "matmul" || c.op_name == "batch_matmul") {
                std::string an = get_arg(c, "x"), bn = get_arg(c, "y");
                if (symtab.count(an) && symtab.count(bn)) {
                    const auto &ash = symtab[an].shape;
                    const auto &bsh = symtab[bn].shape;
                    if (ash.size() >= 2 && bsh.size() >= 2) {
                        inf = ash;
                        bool ty = symtab.count(get_arg(c, "transpose_y")) && !symtab[get_arg(c, "transpose_y")].const_i64.empty()
                                  && symtab[get_arg(c, "transpose_y")].const_i64[0] != 0;
                        inf.back() = ty ? bsh[bsh.size() - 2] : bsh.back();
                    }
                }
            } else if (c.op_name == "slice_by_index") {
                std::string xn = get_arg(c, "x");
                if (symtab.count(xn) && symtab.count(get_arg(c, "begin")) && symtab.count(get_arg(c, "end"))) {
                    const auto &xsh = symtab[xn].shape;
                    const auto &bv = symtab[get_arg(c, "begin")].const_i64;
                    const auto &ev = symtab[get_arg(c, "end")].const_i64;
                    const auto &sv = symtab.count(get_arg(c, "stride")) ? symtab[get_arg(c, "stride")].const_i64 : std::vector<int64_t>{};
                    const auto &bm = symtab.count(get_arg(c, "begin_mask")) ? symtab[get_arg(c, "begin_mask")].const_i64 : std::vector<int64_t>{};
                    const auto &em = symtab.count(get_arg(c, "end_mask")) ? symtab[get_arg(c, "end_mask")].const_i64 : std::vector<int64_t>{};
                    for (size_t k = 0; k < xsh.size(); ++k) {
                        int64_t dim = (int64_t)xsh[k];
                        int64_t st_v = (k < sv.size() && sv[k] > 0) ? sv[k] : 1;
                        int64_t bg_v = (k < bm.size() && bm[k] != 0) ? 0 : (k < bv.size() ? bv[k] : 0);
                        int64_t ed_v = (k < em.size() && em[k] != 0) ? dim : (k < ev.size() ? ev[k] : dim);
                        if (bg_v < 0) bg_v += dim;
                        if (ed_v < 0) ed_v += dim;
                        bg_v = std::max<int64_t>(0, std::min<int64_t>(dim, bg_v));
                        ed_v = std::max<int64_t>(0, std::min<int64_t>(dim, ed_v));
                        inf.push_back((uint32_t)((ed_v > bg_v) ? ((ed_v - bg_v + st_v - 1) / st_v) : 1));
                    }
                }
            } else if (c.op_name == "concat") {
                std::string vs = get_arg(c, "values");
                if (!vs.empty() && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
                auto parts = split_top_level(vs, ',');
                if (!parts.empty() && symtab.count(parts[0])) {
                    inf = symtab[parts[0]].shape;
                    int64_t ax = 0;
                    if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                        ax = symtab[get_arg(c, "axis")].const_i64[0];
                    if (ax < 0) ax += (int64_t)inf.size();
                    if (ax >= 0 && (size_t)ax < inf.size()) {
                        uint32_t sum = 0u;
                        for (const auto &pt : parts) if (symtab.count(pt) && (size_t)ax < symtab[pt].shape.size()) sum += symtab[pt].shape[(size_t)ax];
                        inf[(size_t)ax] = sum;
                    }
                }
            } else if (c.op_name == "reduce_sum" || c.op_name == "reduce_max" || c.op_name == "reduce_mean" ||
                       c.op_name == "reduce_argmax" || c.op_name == "reduce_log_sum_exp") {
                std::string xn = get_arg(c, "x");
                if (symtab.count(xn)) {
                    const auto &xsh = symtab[xn].shape;
                    bool kd = symtab.count(get_arg(c, "keep_dims")) && !symtab[get_arg(c, "keep_dims")].const_i64.empty()
                              && symtab[get_arg(c, "keep_dims")].const_i64[0] != 0;
                    std::vector<int64_t> axv;
                    if (symtab.count(get_arg(c, "axes"))) axv = symtab[get_arg(c, "axes")].const_i64;
                    else if (symtab.count(get_arg(c, "axis"))) axv = symtab[get_arg(c, "axis")].const_i64;
                    for (auto &a : axv) if (a < 0) a += (int64_t)xsh.size();
                    for (size_t k = 0; k < xsh.size(); ++k) {
                        bool is_red = std::find(axv.begin(), axv.end(), (int64_t)k) != axv.end();
                        if (is_red) { if (kd) inf.push_back(1u); }
                        else inf.push_back(xsh[k]);
                    }
                }
            } else if (c.op_name == "add" || c.op_name == "sub" || c.op_name == "mul" ||
                       c.op_name == "real_div" || c.op_name == "minimum" || c.op_name == "maximum" ||
                       c.op_name == "equal" || c.op_name == "greater" || c.op_name == "less" ||
                       c.op_name == "greater_equal" || c.op_name == "select") {
                auto bcast2 = [](const std::vector<uint32_t> &a, const std::vector<uint32_t> &b) {
                    size_t r = std::max(a.size(), b.size());
                    std::vector<uint32_t> out(r, 1u);
                    for (size_t k = 0; k < r; ++k) {
                        uint32_t da = (k + a.size() >= r) ? a[k + a.size() - r] : 1u;
                        uint32_t db = (k + b.size() >= r) ? b[k + b.size() - r] : 1u;
                        out[k] = std::max(da, db);
                    }
                    return out;
                };
                if (c.op_name == "select") {
                    std::string cn = get_arg(c, "cond"), an = get_arg(c, "a"), bn = get_arg(c, "b");
                    std::vector<uint32_t> sc = symtab.count(cn) ? symtab[cn].shape : std::vector<uint32_t>{};
                    std::vector<uint32_t> sa = symtab.count(an) ? symtab[an].shape : std::vector<uint32_t>{};
                    std::vector<uint32_t> sb = symtab.count(bn) ? symtab[bn].shape : std::vector<uint32_t>{};
                    inf = bcast2(sc, bcast2(sa, sb));
                } else {
                    std::string xn = get_arg(c, "x"), yn = get_arg(c, "y");
                    std::vector<uint32_t> sx = symtab.count(xn) ? symtab[xn].shape : std::vector<uint32_t>{};
                    std::vector<uint32_t> sy = symtab.count(yn) ? symtab[yn].shape : std::vector<uint32_t>{};
                    inf = bcast2(sx, sy);
                }
            } else {
                std::string xn = get_arg(c, "x");
                if (symtab.count(xn)) inf = symtab[xn].shape;
            }
            if (!inf.empty() && !has_unknown_dim(inf)) {
                c.out_shape = inf;
                symtab[c.out_name].shape = inf;
            } else {
                fail_reason = "dynamic shape infer failed for " + c.op_name;
                return false;
            }
        }

        /* Pass-through zero-copy aliases */
        if (c.op_name == "cast" || c.op_name == "identity" || c.op_name == "reshape" ||
            c.op_name == "squeeze" || c.op_name == "expand_dims") {
            std::string xn = get_arg(c, "x");
            auto it_t = tid_map.find(xn);
            if (it_t == tid_map.end()) {
                fail_reason = "missing input for " + c.op_name;
                return false;
            }
            bind_alias(c.out_name, it_t->second, &c.out_shape);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "pixel_buffer_to_tensor") {
            std::string xn = get_arg(c, "input");
            if (xn.empty()) xn = get_arg(c, "x");
            auto it_t = tid_map.find(xn);
            auto it_s = symtab.find(xn);
            if (it_t == tid_map.end() || it_s == symtab.end() || it_s->second.shape.size() < 2) {
                fail_reason = "pixel_buffer_to_tensor missing input";
                return false;
            }
            uint32_t H = it_s->second.shape[0], W = it_s->second.shape[1];
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            symtab[c.out_name].dtype = "fp16";
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_BGRA8_TO_NCHW_F16;
            op.n_inputs = 1u;
            op.in[0] = it_t->second;
            op.out = oid;
            op.p[0] = H;
            op.p[1] = W;
            op.p[2] = 0u;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "conv") {
            std::string xn = get_arg(c, "x");
            std::string wn = get_arg(c, "weight");
            std::string bn = get_arg(c, "bias");
            auto it_x = symtab.find(xn);
            auto it_w = symtab.find(wn);
            if (tid_map.find(xn) == tid_map.end() || it_x == symtab.end() || it_w == symtab.end() || !it_w->second.is_const) {
                fail_reason = "conv missing input/const weight";
                return false;
            }
            const auto &xsh = it_x->second.shape;
            const auto &wsh = it_w->second.shape;
            if (xsh.size() > 4 || (wsh.size() != 3 && wsh.size() != 4)) {
                fail_reason = "conv unsupported rank";
                return false;
            }
            const bool is_1d = (wsh.size() == 3);
            std::array<uint32_t, 4> xd4;
            if (is_1d && xsh.size() == 3) xd4 = { xsh[0], xsh[1], 1u, xsh[2] };
            else xd4 = normalize_dims4(xsh);
            uint32_t Co = wsh[0], Ci_g = wsh[1];
            uint32_t KH = is_1d ? 1u : wsh[2];
            uint32_t KW = is_1d ? wsh[2] : wsh[3];
            uint32_t Nb = xd4[0], Ci = xd4[1], Hi = xd4[2], Wi = xd4[3];
            uint32_t groups = 1u;
            std::string gs = get_arg(c, "groups");
            if (!gs.empty() && symtab.count(gs) && !symtab[gs].const_i64.empty()) groups = (uint32_t)symtab[gs].const_i64[0];
            uint32_t sh = 1u, sw = 1u, ph = 0u, pw = 0u, dh = 1u, dw = 1u;
            auto parse_i64_vec = [&](const std::string &argnm) -> std::vector<int64_t> {
                if (argnm.empty() || !symtab.count(argnm)) return {};
                return symtab[argnm].const_i64;
            };
            auto stv = parse_i64_vec(get_arg(c, "strides"));
            if (stv.size() == 1) { sw = (uint32_t)stv[0]; }
            else if (stv.size() >= 2) { sh = (uint32_t)stv[0]; sw = (uint32_t)stv[1]; }
            auto dlv = parse_i64_vec(get_arg(c, "dilations"));
            if (dlv.size() == 1) { dw = (uint32_t)dlv[0]; }
            else if (dlv.size() >= 2) { dh = (uint32_t)dlv[0]; dw = (uint32_t)dlv[1]; }
            if (dh != 1u || dw != 1u) { fail_reason = "dilated conv unsupported"; return false; }

            uint32_t pt = 0u, pb = 0u, pl = 0u, pr = 0u;
            std::string ptype = symtab.count(get_arg(c, "pad_type")) ? symtab[get_arg(c, "pad_type")].str_val : "valid";
            auto pv = parse_i64_vec(get_arg(c, "pad"));
            if (ptype == "custom") {
                if (pv.size() == 2) { pl = (uint32_t)pv[0]; pr = (uint32_t)pv[1]; }
                else if (pv.size() >= 4) { pt = (uint32_t)pv[0]; pb = (uint32_t)pv[1]; pl = (uint32_t)pv[2]; pr = (uint32_t)pv[3]; }
            } else if (ptype == "same") {
                uint32_t Ho = (Hi + sh - 1u) / sh, Wo = (Wi + sw - 1u) / sw;
                uint32_t pht = ((Ho - 1u) * sh + KH > Hi) ? ((Ho - 1u) * sh + KH - Hi) : 0u;
                uint32_t pwt = ((Wo - 1u) * sw + KW > Wi) ? ((Wo - 1u) * sw + KW - Wi) : 0u;
                pt = pht >> 1; pb = pht - pt;
                pl = pwt >> 1; pr = pwt - pl;
            }

            uint16_t x_tid = tid_map[xn];
            if (pt != pb || pl != pr) {
                std::vector<uint32_t> pad_sh;
                if (xsh.size() == 3) pad_sh = { Nb, Ci, Wi + pl + pr };
                else pad_sh = { Nb, Ci, Hi + pt + pb, Wi + pl + pr };
                uint16_t pad_oid = alloc_interm(xn + "_cpad_" + std::to_string(ci), pad_sh, (int)ci);
                x1e_npu_graph_op_t pop = {};
                pop.opcode = X1E_NPU_GOP_PAD;
                pop.n_inputs = 1u; pop.in[0] = x_tid; pop.out = pad_oid;
                pop.p[0] = X1E_NPU_PAD_CONST; pop.p[1] = 0u;
                for (int k = 0; k < 4; ++k) pop.p[2 + k] = xd4[k];
                pop.p[6] = 0u; pop.p[7] = 0u; pop.p[8] = pt; pop.p[9] = pl;
                g_ops.push_back(pop);
                x_tid = pad_oid;
                Hi += pt + pb;
                Wi += pl + pr;
                ph = 0u;
                pw = 0u;
            } else {
                ph = pt;
                pw = pl;
            }

            std::vector<float> wvals = it_w->second.const_f32;
            std::vector<float> bvals(Co, 0.0f);
            bool has_bias = false;
            if (!bn.empty() && symtab.count(bn) && symtab[bn].is_const && symtab[bn].const_f32.size() == Co) {
                bvals = symtab[bn].const_f32;
                has_bias = true;
            }

            std::string cur_out = c.out_name;
            auto cur_sh = c.out_shape;
            uint8_t fused_act = X1E_NPU_ACT_NONE;

            /* Fuse immediate consumer batch_norm and/or activation when single-use */
            size_t look = ci + 1;
            while (look < calls.size() && calls[look - 1].use_count == 1) {
                MilCall &nx = calls[look];
                if (nx.op_name == "batch_norm" && get_arg(nx, "x") == cur_out) {
                    const auto &gm = symtab[get_arg(nx, "gamma")].const_f32;
                    const auto &bt = symtab[get_arg(nx, "beta")].const_f32;
                    const auto &mn = symtab[get_arg(nx, "mean")].const_f32;
                    const auto &vr = symtab[get_arg(nx, "variance")].const_f32;
                    float eps = 1e-5f;
                    if (symtab.count(get_arg(nx, "epsilon")) && !symtab[get_arg(nx, "epsilon")].const_f32.empty())
                        eps = symtab[get_arg(nx, "epsilon")].const_f32[0];
                    if (gm.size() == Co && bt.size() == Co && mn.size() == Co && vr.size() == Co) {
                        size_t k_per_oc = wvals.size() / Co;
                        for (uint32_t oc = 0; oc < Co; ++oc) {
                            float sc = gm[oc] / sqrtf(vr[oc] + eps);
                            for (size_t k = 0; k < k_per_oc; ++k) wvals[oc * k_per_oc + k] *= sc;
                            bvals[oc] = (bvals[oc] - mn[oc]) * sc + bt[oc];
                        }
                        has_bias = true;
                        nx.eliminated = true;
                        cur_out = nx.out_name;
                        if (!has_unknown_dim(nx.out_shape)) cur_sh = nx.out_shape;
                        else nx.out_shape = cur_sh;
                        symtab[cur_out].shape = cur_sh;
                        look++;
                        continue;
                    }
                }
                uint8_t a = map_act_code(nx.op_name);
                if (a != X1E_NPU_ACT_NONE && get_arg(nx, "x") == cur_out && fused_act == X1E_NPU_ACT_NONE) {
                    fused_act = a;
                    nx.eliminated = true;
                    cur_out = nx.out_name;
                    if (!has_unknown_dim(nx.out_shape)) cur_sh = nx.out_shape;
                    else nx.out_shape = cur_sh;
                    symtab[cur_out].shape = cur_sh;
                    look++;
                    continue;
                }
                break;
            }

            auto cur_od4 = (is_1d && cur_sh.size() == 3)
                         ? std::array<uint32_t, 4>{ cur_sh[0], cur_sh[1], 1u, cur_sh[2] }
                         : normalize_dims4(cur_sh);
            bool is_dw3 = (groups == Ci && Ci == Co && KH == 3u && KW == 3u && sh == sw && ph == pw);
            uint32_t K_col = Ci_g * KH * KW;
            const uint32_t out_hw = cur_od4[2] * cur_od4[3];
            const char *qf32_env = getenv("X1E_ANE_QF32_MODE");
            const int qf32_mode = (qf32_env && *qf32_env) ? atoi(qf32_env) : 0;
            bool want_qf32 = false;
            const bool is_1x1_s1_qf32_ok = (KH == 1u && KW == 1u && sh == 1u && sw == 1u && ph == 0u && pw == 0u);
            const bool is_1x1_s2_qf32_ok = (KH == 1u && KW == 1u && sh == 2u && sw == 2u && ph == 0u && pw == 0u);
            const bool is_1x1_qf32_ok = is_1x1_s1_qf32_ok;
            const bool is_3x3_qf32_ok = (KH == 3u && KW == 3u && (sh == 1u || sh == 2u) && (sw == 1u || sw == 2u) &&
                                         ph <= 1u && pw <= 1u);
            if (!is_dw3 && dh == 1u && dw == 1u && (is_1x1_qf32_ok || is_1x1_s2_qf32_ok || is_3x3_qf32_ok)) {
                if (groups == 1u && Ci <= 4u && is_3x3_qf32_ok) {
                    /* Default minimal exact set: cr_td op5 (3->32 480x480) & cr_rec op[0] must stay QF32 to pass out=5 norm_ratio>=0.95 */
                    want_qf32 = true;
                } else if (groups == 1u && is_1x1_qf32_ok && ((Nb == 1u && Co <= 4u && Ci <= 32u && out_hw >= 128u) || out_hw == 1u || (out_hw == 900u && Ci >= 440u))) {
                    /* 1x1x1 SE layers (0.05% MACs) + 4x 30x30 FPN merge layers */
                    want_qf32 = true;
                } else if (groups == 1u && qf32_mode >= 1 && qf32_mode <= 3) {
                    if (is_1x1_qf32_ok && out_hw <= 900u) {
                        want_qf32 = true;
                    } else if (qf32_mode >= 2 && is_3x3_qf32_ok && out_hw <= 900u) {
                        want_qf32 = true;
                    } else if (qf32_mode >= 3 && (is_1x1_qf32_ok || is_3x3_qf32_ok) && out_hw <= 3600u) {
                        want_qf32 = true;
                    }
                } else if (groups == 1u && qf32_mode == 4) {
                    /* Targeted cr_td table_score FPN branch (L544..L627) */
                    auto has_pref = [&](const char *p) { return cur_out.find(p) != std::string::npos; };
                    if (has_pref("var_1915") || has_pref("input_5_cast") || has_pref("input_129") ||
                        has_pref("input_11_cast") || has_pref("var_1981") || has_pref("input_133") ||
                        has_pref("input_137") || has_pref("input_139") || has_pref("input_143") ||
                        has_pref("input_4_cast") || has_pref("input_145") || has_pref("input_165") ||
                        has_pref("input_169")) {
                        if (is_1x1_qf32_ok || is_3x3_qf32_ok) want_qf32 = true;
                    }
                } else if (qf32_mode == 5) {
                    if ((is_1x1_qf32_ok || is_3x3_qf32_ok) && out_hw >= 14400u) want_qf32 = true;
                } else if (qf32_mode == 6) {
                    if ((is_1x1_qf32_ok || is_3x3_qf32_ok) && groups > 1u) want_qf32 = true;
                } else if (qf32_mode == 7) {
                    if ((is_1x1_qf32_ok || is_3x3_qf32_ok) && (out_hw >= 14400u || groups > 1u)) want_qf32 = true;
                } else if (qf32_mode == 8) {
                    /* cr_rec op[0]+op[1] 3x3 test (without slow Transformer 1x1) */
                    if (Ci <= 24u && Co <= 24u && is_3x3_qf32_ok && groups == 1u) want_qf32 = true;
                } else if (qf32_mode == 9) {
                    want_qf32 = true;
                } else if (qf32_mode == 10) {
                    if (is_1x1_s2_qf32_ok && groups == 1u) want_qf32 = true;
                }
            }
            /* NCHW KxK convs now run weights-as-A on the DSP (x1e_hmx_conv2d_nchw_t), which wants raw
             * [Co, K_col] weights; prepacked B-layout weights would force the old im2col+scatter path.
             * Keep prepacking disabled (X1E_ANE_CONV_PREPACK=1 restores it for A/B comparison). */
            static const bool kConvPrepack = getenv("X1E_ANE_CONV_PREPACK") && atoi(getenv("X1E_ANE_CONV_PREPACK")) != 0;
            bool prepack_conv = (!want_qf32 && kConvPrepack && !is_dw3 && groups == 1u && (KH > 1u || KW > 1u) && K_col >= 16u && Co >= 16u &&
                                 (Nb * cur_od4[2] * cur_od4[3]) >= 16u);
            uint32_t wd4[4] = { Co, Ci_g, KH, KW };
            /* Odd-width KxK convs with stride_w 1/2 run the DSP's row-buffered B pack, which wants each
             * kernel row padded with one zero tap (KW -> KW+1). Pad once here instead of per call on the
             * DSP (实测 32 ms/frame for cr_td when done at run time). Only shapes that are sure to take
             * x1e_hmx_conv2d_nchw_t: the skel refuses padded weights on any other path. */
            bool kw_padded = false;
            {
                const uint32_t co_g = groups ? Co / groups : 0u;
                const bool shape_ok = (groups == 1u) || (co_g <= 128u && Ci_g >= 4u);
                if (!want_qf32 && !is_dw3 && !prepack_conv && KW >= 3u && (KW & 1u) && (sw == 1u || sw == 2u) &&
                    cur_od4[3] > 0u && shape_ok && getenv("X1E_ANE_NO_KWPAD") == nullptr) {
                    const uint32_t rows = Co * Ci_g * KH;
                    std::vector<float> padded((size_t)rows * (KW + 1u), 0.0f);
                    for (uint32_t r = 0; r < rows; ++r)
                        for (uint32_t k = 0; k < KW; ++k) padded[(size_t)r * (KW + 1u) + k] = wvals[(size_t)r * KW + k];
                    wvals.swap(padded);
                    wd4[3] = KW + 1u;
                    kw_padded = true;
                }
            }
            uint16_t wid = 0;
            bool a_prepacked = false, ig3 = false;
            std::vector<uint16_t> a_packed_wt;
            /* Default on since the 2026-12-17 deploy (aned 3199cd72 + skel 54ea522f, ABI 0x00010012; cr_td passes
             * the whole-distribution strict gate 57 -> 56/70). Needs an ABI >= 0x00010012 skel: an older skel
             * would read IG3 weights as the old layout. X1E_ANE_IG3=0 or X1E_ANE_NO_IG3 forces off. */
            static const bool kIg3 = getenv("X1E_ANE_NO_IG3") == nullptr &&
                                     !(getenv("X1E_ANE_IG3") && atoi(getenv("X1E_ANE_IG3")) == 0);
            if (!prepack_conv && !want_qf32 && !is_dw3 && kIg3 && getenv("X1E_ANE_NO_APREPACK") == nullptr &&
                try_a_prepack_ig3_conv(Nb, Ci, Hi, Wi, Co, KH, KW, sh, sw, ph, pw, cur_od4[2], cur_od4[3], groups,
                                       kw_padded, wvals, a_packed_wt)) {
                a_prepacked = true;
                ig3 = true;
                kw_padded = false; /* IG3 weights carry their own kw padding; the flag means the im2col layout */
                uint32_t pk_bytes = (uint32_t)(a_packed_wt.size() * 2u);
                uint32_t pk_off = wt_dedup.intern_raw(a_packed_wt.data(), pk_bytes);
                x1e_npu_graph_tensor_t wt = {};
                wt.loc = X1E_NPU_TLOC_EXT_BUF; wt.dtype = X1E_NPU_DTYPE_FP16;
                wt.ext_idx = 1u; wt.byte_offset = pk_off; wt.byte_size = pk_bytes;
                wt.dims[0] = Co; wt.dims[1] = Ci / groups; wt.dims[2] = 3u; wt.dims[3] = 4u;
                wid = (uint16_t)g_tensors.size();
                g_tensors.push_back(wt);
            } else if (prepack_conv) {
                /* Reserve packed layout buffer right after raw buffer so PREPACK_HMX_F16 transforms at loadModel */
                uint32_t raw_bytes = (uint32_t)wvals.size() * 2u;
                uint32_t pk_bytes = (((Co + 31u) >> 5) * ((K_col + 31u) >> 5)) * 2048u;
                std::vector<uint16_t> raw_f16(wvals.size());
                for (size_t i = 0; i < wvals.size(); ++i) raw_f16[i] = f32_to_f16_bits(wvals[i]);
                uint32_t pk_off = wt_dedup.intern_prepack(raw_f16.data(), raw_bytes, Co, K_col, 1u);
                x1e_npu_graph_tensor_t wt = {};
                wt.loc = X1E_NPU_TLOC_EXT_BUF; wt.dtype = X1E_NPU_DTYPE_HMX_F16_PREPACK;
                wt.ext_idx = 1u; wt.byte_offset = pk_off; wt.byte_size = pk_bytes;
                wt.dims[0] = Co; wt.dims[1] = Ci_g; wt.dims[2] = KH; wt.dims[3] = KW;
                wid = (uint16_t)g_tensors.size();
                g_tensors.push_back(wt);
            } else if (!want_qf32 && !is_dw3 && !(KH == 1u && KW == 1u && sh == 1u && sw == 1u && ph == 0u && pw == 0u &&
                                    Nb == 1u && Co <= 4u && Ci <= 24u && (cur_od4[2] * cur_od4[3]) >= 128u) &&
                       getenv("X1E_ANE_NO_APREPACK") == nullptr &&
                       try_a_prepack_nchw_conv(Nb, Ci, Hi, Wi, Co, KH, KW, sh, sw, ph, pw,
                                               cur_od4[2], cur_od4[3], groups, kw_padded, wvals, a_packed_wt)) {
                a_prepacked = true;
                uint32_t pk_bytes = (uint32_t)(a_packed_wt.size() * 2u);
                uint32_t pk_off = wt_dedup.intern_raw(a_packed_wt.data(), pk_bytes);
                x1e_npu_graph_tensor_t wt = {};
                wt.loc = X1E_NPU_TLOC_EXT_BUF; wt.dtype = X1E_NPU_DTYPE_FP16;
                wt.ext_idx = 1u; wt.byte_offset = pk_off; wt.byte_size = pk_bytes;
                wt.dims[0] = wd4[0]; wt.dims[1] = wd4[1]; wt.dims[2] = wd4[2]; wt.dims[3] = wd4[3];
                wid = (uint16_t)g_tensors.size();
                g_tensors.push_back(wt);
            } else {
                wid = append_wt_f16(wvals, wd4, X1E_NPU_DTYPE_FP16);
            }
            uint16_t bid = 0;
            if (has_bias) {
                uint32_t bd4[4] = { 1u, 1u, 1u, Co };
                bid = append_wt_f16(bvals, bd4, X1E_NPU_DTYPE_FP16);
            }

            uint16_t oid = alloc_interm(cur_out, cur_sh);
            x1e_npu_graph_op_t op = {};
            if (is_dw3) {
                op.opcode = X1E_NPU_GOP_DWCONV3_F16;
                op.act = fused_act;
                op.n_inputs = has_bias ? 3u : 2u;
                op.in[0] = x_tid; op.in[1] = wid; if (has_bias) op.in[2] = bid;
                op.out = oid;
                op.p[0] = Co; op.p[1] = Hi; op.p[2] = Wi; op.p[3] = sh; op.p[4] = ph;
                op.p[5] = cur_od4[2]; op.p[6] = cur_od4[3]; op.p[7] = Nb;
            } else {
                op.opcode = X1E_NPU_GOP_CONV2D_F16;
                op.act = fused_act;
                if (kw_padded) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_KW_PADDED;
                if (a_prepacked) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_A_PREPACKED;
                if (ig3) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_IG3;
                if (want_qf32) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_QF32;
                op.n_inputs = has_bias ? 3u : 2u;
                op.in[0] = x_tid; op.in[1] = wid; if (has_bias) op.in[2] = bid;
                op.out = oid;
                op.p[0] = Nb; op.p[1] = Ci; op.p[2] = Hi; op.p[3] = Wi;
                op.p[4] = Co; op.p[5] = KH; op.p[6] = KW;
                op.p[7] = sh; op.p[8] = sw; op.p[9] = ph; op.p[10] = pw; op.p[11] = groups;
            }
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "linear" || c.op_name == "matmul" || c.op_name == "batch_matmul") {
            std::string an = get_arg(c, c.op_name == "linear" ? "x" : "x");
            std::string bn = get_arg(c, c.op_name == "linear" ? "weight" : "y");
            std::string bias_nm = (c.op_name == "linear") ? get_arg(c, "bias") : "";
            auto it_a = symtab.find(an), it_b = symtab.find(bn);
            if (tid_map.find(an) == tid_map.end() || it_a == symtab.end() || it_b == symtab.end()) {
                fail_reason = c.op_name + " missing input";
                return false;
            }
            const auto &ash = it_a->second.shape;
            const auto &bsh = it_b->second.shape;
            bool is_batched = (bsh.size() >= 3 || (c.op_name == "batch_matmul" && ash.size() >= 3));
            if (!is_batched && ash.size() >= 2 && bsh.size() == 2) {
                uint32_t K = ash.back();
                uint32_t M = K ? (tensor_elms(ash) / K) : 0u;
                bool trans_y = (c.op_name == "linear");
                if (symtab.count(get_arg(c, "transpose_y")) && !symtab[get_arg(c, "transpose_y")].const_i64.empty()) {
                    trans_y = symtab[get_arg(c, "transpose_y")].const_i64[0] != 0;
                }
                uint32_t N = trans_y ? bsh[0] : bsh[1];
                std::vector<float> wvals;
                uint16_t wid = 0;
                if (it_b->second.is_const) {
                    wvals = it_b->second.const_f32;
                    if (!trans_y) {
                        /* Transpose const [K, N] -> [N, K] once at compile time for HMX PREPACK */
                        std::vector<float> tr((size_t)N * K);
                        for (uint32_t k = 0; k < K; ++k)
                            for (uint32_t n = 0; n < N; ++n)
                                tr[(size_t)n * K + k] = wvals[(size_t)k * N + n];
                        wvals.swap(tr);
                        trans_y = true;
                    }
                    uint32_t raw_bytes = (uint32_t)wvals.size() * 2u;
                    uint32_t pk_bytes = (((N + 31u) >> 5) * ((K + 31u) >> 5)) * 2048u;
                    std::vector<uint16_t> raw_f16(wvals.size());
                    for (size_t i = 0; i < wvals.size(); ++i) raw_f16[i] = f32_to_f16_bits(wvals[i]);
                    uint32_t pk_off = wt_dedup.intern_prepack(raw_f16.data(), raw_bytes, N, K, 1u);
                    x1e_npu_graph_tensor_t wt = {};
                    wt.loc = X1E_NPU_TLOC_EXT_BUF; wt.dtype = X1E_NPU_DTYPE_HMX_F16_PREPACK;
                    wt.ext_idx = 1u; wt.byte_offset = pk_off; wt.byte_size = pk_bytes;
                    wt.dims[0] = 1u; wt.dims[1] = 1u; wt.dims[2] = N; wt.dims[3] = K;
                    wid = (uint16_t)g_tensors.size();
                    g_tensors.push_back(wt);
                } else {
                    if (tid_map.find(bn) == tid_map.end()) { fail_reason = "missing dyn matmul B"; return false; }
                    wid = tid_map[bn];
                }

                bool has_bias = false;
                uint16_t bid = 0;
                if (!bias_nm.empty() && symtab.count(bias_nm) && symtab[bias_nm].is_const) {
                    uint32_t bd4[4] = { 1u, 1u, 1u, N };
                    bid = append_wt_f16(symtab[bias_nm].const_f32, bd4, X1E_NPU_DTYPE_FP16);
                    has_bias = true;
                }
                std::string cur_out = c.out_name;
                auto cur_sh = c.out_shape;
                uint8_t fused_act = X1E_NPU_ACT_NONE;
                if (ci + 1 < calls.size() && c.use_count == 1) {
                    MilCall &nx = calls[ci + 1];
                    uint8_t a = map_act_code(nx.op_name);
                    if (a != X1E_NPU_ACT_NONE && get_arg(nx, "x") == cur_out) {
                        fused_act = a;
                        nx.eliminated = true;
                        cur_out = nx.out_name;
                        if (!has_unknown_dim(nx.out_shape)) cur_sh = nx.out_shape;
                        else nx.out_shape = cur_sh;
                        symtab[cur_out].shape = cur_sh;
                    }
                }
                uint16_t oid = alloc_interm(cur_out, cur_sh);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_GEMM_F16;
                op.flags = trans_y ? X1E_NPU_GEMM_FLAG_TRANSB : 0u;
                if (has_bias) op.flags |= X1E_NPU_GEMM_FLAG_HAS_BIAS;
                op.act = fused_act;
                op.n_inputs = has_bias ? 3u : 2u;
                op.in[0] = tid_map[an]; op.in[1] = wid; if (has_bias) op.in[2] = bid;
                op.out = oid;
                op.p[0] = M; op.p[1] = N; op.p[2] = K; op.p[3] = 0u;
                g_ops.push_back(op);
            } else {
                /* Batched matmul: [B, M, K] x [B, K, N] */
                if (ash.size() < 2 || bsh.size() < 2) { fail_reason = "matmul rank < 2"; return false; }
                int bt = get_or_upload_const(bn);
                if (bt < 0) { fail_reason = "missing batch_matmul B"; return false; }
                uint32_t B = 1u;
                for (size_t i = 0; i + 2 < ash.size(); ++i) B *= ash[i];
                uint32_t M = ash[ash.size() - 2], K = ash[ash.size() - 1];
                uint32_t N = bsh[bsh.size() - 1];
                uint16_t oid = alloc_interm(c.out_name, c.out_shape);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_MATMUL_BATCH;
                op.n_inputs = 2u;
                op.in[0] = tid_map[an]; op.in[1] = (uint16_t)bt;
                op.out = oid;
                op.p[0] = B; op.p[1] = M; op.p[2] = N; op.p[3] = K;
                g_ops.push_back(op);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "add" || c.op_name == "sub" || c.op_name == "mul" ||
            c.op_name == "real_div" || c.op_name == "minimum" || c.op_name == "maximum") {
            std::string xn = get_arg(c, "x"), yn = get_arg(c, "y");
            int tx = get_or_upload_const(xn), ty = get_or_upload_const(yn);
            if (tx < 0 || ty < 0) { fail_reason = "binary op missing arg"; return false; }
            uint32_t elms_o = tensor_elms(c.out_shape);
            uint32_t elms_a = symtab.count(xn) ? tensor_elms(symtab[xn].shape) : 1u;
            uint32_t elms_b = symtab.count(yn) ? tensor_elms(symtab[yn].shape) : 1u;
            bool comm = (c.op_name == "add" || c.op_name == "mul" || c.op_name == "minimum" || c.op_name == "maximum");
            if (comm && elms_a < elms_o && elms_b == elms_o) {
                std::swap(tx, ty);
                std::swap(xn, yn);
                std::swap(elms_a, elms_b);
            }
            uint32_t bin_op = X1E_NPU_BIN_ADD;
            if (c.op_name == "sub") bin_op = X1E_NPU_BIN_SUB;
            else if (c.op_name == "mul") bin_op = X1E_NPU_BIN_MUL;
            else if (c.op_name == "real_div") bin_op = X1E_NPU_BIN_DIV;
            else if (c.op_name == "minimum") bin_op = X1E_NPU_BIN_MIN;
            else if (c.op_name == "maximum") bin_op = X1E_NPU_BIN_MAX;

            uint32_t bmode = 0u, p2 = 1u, p3 = 1u;
            if (elms_a != elms_o || elms_b != elms_o) {
                if (elms_a == elms_o && elms_b == 1u) {
                    bmode = 1u;
                } else {
                    auto od4 = normalize_dims4(c.out_shape);
                    auto ad4 = symtab.count(xn) ? normalize_dims4(symtab[xn].shape) : std::array<uint32_t,4>{1,1,1,1};
                    auto bd4 = symtab.count(yn) ? normalize_dims4(symtab[yn].shape) : std::array<uint32_t,4>{1,1,1,1};
                    if (ad4 == od4 && bd4[1] == od4[1] && bd4[2] == 1u && bd4[3] == 1u && bd4[0] == 1u) {
                        bmode = 2u; p2 = od4[1]; p3 = od4[2] * od4[3];
                    } else if (ad4 == od4 && bd4[0] == 1u && bd4[1] == 1u && bd4[2] == 1u && bd4[3] == od4[3]) {
                        bmode = 3u; p2 = bd4[3];
                    } else {
                        bmode = 4u;
                    }
                }
            }
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_BINARY_EW;
            op.n_inputs = 2u; op.in[0] = (uint16_t)tx; op.in[1] = (uint16_t)ty; op.out = oid;
            op.p[0] = bin_op; op.p[1] = bmode; op.p[2] = p2; op.p[3] = p3;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (map_act_code(c.op_name) != X1E_NPU_ACT_NONE ||
            c.op_name == "sqrt" || c.op_name == "rsqrt" || c.op_name == "abs" || c.op_name == "neg") {
            std::string xn = get_arg(c, "x");
            if (tid_map.find(xn) == tid_map.end()) { fail_reason = "unary missing x"; return false; }
            uint8_t uact = map_act_code(c.op_name);
            if (c.op_name == "sqrt") uact = X1E_NPU_ACT_SQRT;
            else if (c.op_name == "rsqrt") uact = X1E_NPU_ACT_RSQRT;
            else if (c.op_name == "abs") uact = X1E_NPU_ACT_ABS;
            else if (c.op_name == "neg") uact = X1E_NPU_ACT_NEG;
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_UNARY_ACT;
            op.act = uact; op.n_inputs = 1u; op.in[0] = tid_map[xn]; op.out = oid; op.p[0] = uact;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "batch_norm" || c.op_name == "layer_norm") {
            std::string xn = get_arg(c, "x");
            if (tid_map.find(xn) == tid_map.end()) { fail_reason = "norm missing x"; return false; }
            float eps = 1e-5f;
            if (symtab.count(get_arg(c, "epsilon")) && !symtab[get_arg(c, "epsilon")].const_f32.empty())
                eps = symtab[get_arg(c, "epsilon")].const_f32[0];
            uint32_t eps_u = 0; memcpy(&eps_u, &eps, 4);
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_NORM;
            op.out = oid;
            op.p[1] = eps_u;
            if (c.op_name == "batch_norm") {
                const auto &gm = symtab[get_arg(c, "gamma")].const_f32;
                const auto &bt = symtab[get_arg(c, "beta")].const_f32;
                const auto &mn = symtab[get_arg(c, "mean")].const_f32;
                const auto &vr = symtab[get_arg(c, "variance")].const_f32;
                uint32_t C = (uint32_t)gm.size();
                std::vector<float> sg(C), sb(C);
                for (uint32_t i = 0; i < C; ++i) {
                    sg[i] = gm[i] / sqrtf(vr[i] + eps);
                    sb[i] = bt[i] - mn[i] * sg[i];
                }
                uint32_t cd4[4] = {1u, 1u, 1u, C};
                uint16_t gid = append_wt_f16(sg, cd4, X1E_NPU_DTYPE_FP16);
                uint16_t bid = append_wt_f16(sb, cd4, X1E_NPU_DTYPE_FP16);
                auto od4 = normalize_dims4(c.out_shape);
                op.n_inputs = 3u; op.in[0] = tid_map[xn]; op.in[1] = gid; op.in[2] = bid;
                op.p[0] = X1E_NPU_NORM_BATCH; op.p[2] = od4[0]; op.p[3] = od4[1]; op.p[4] = od4[2] * od4[3];
            } else {
                int gid = get_or_upload_const(get_arg(c, "gamma"));
                int bid = get_or_upload_const(get_arg(c, "beta"));
                uint32_t D = c.out_shape.empty() ? 1u : c.out_shape.back();
                op.p[0] = X1E_NPU_NORM_LAYER; op.p[2] = D;
                op.in[0] = tid_map[xn]; op.n_inputs = 1u;
                if (gid >= 0) { op.in[1] = (uint16_t)gid; op.n_inputs = 2u; }
                if (bid >= 0) { op.in[2] = (uint16_t)bid; op.n_inputs = 3u; }
            }
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "softmax") {
            std::string xn = get_arg(c, "x");
            if (tid_map.find(xn) == tid_map.end()) { fail_reason = "softmax missing x"; return false; }
            const auto &xsh = symtab[xn].shape;
            size_t R = xsh.size();
            int64_t ax = (R > 0) ? (int64_t)R - 1 : 0;
            if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                ax = symtab[get_arg(c, "axis")].const_i64[0];
            if (ax < 0 && R > 0) ax += (int64_t)R;

            if (R == 0 || (size_t)ax == R - 1) {
                uint32_t D = c.out_shape.empty() ? 1u : c.out_shape.back();
                uint16_t oid = alloc_interm(c.out_name, c.out_shape);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_SOFTMAX; op.n_inputs = 1u; op.in[0] = tid_map[xn]; op.out = oid;
                op.p[0] = D; op.p[1] = 0u; op.p[2] = 1u;
                g_ops.push_back(op);
            } else {
                if (R > 4 || ax < 0 || (size_t)ax >= R) { fail_reason = "softmax bad axis/rank"; return false; }
                uint32_t outer = 1u, inner = 1u;
                for (size_t k = 0; k < (size_t)ax; ++k) outer *= xsh[k];
                for (size_t k = (size_t)ax + 1; k < R; ++k) inner *= xsh[k];
                uint16_t oid = alloc_interm(c.out_name, c.out_shape);
                x1e_npu_graph_op_t sm = {};
                sm.opcode = X1E_NPU_GOP_SOFTMAX; sm.n_inputs = 1u; sm.in[0] = tid_map[xn]; sm.out = oid;
                sm.p[0] = xsh[(size_t)ax];
                sm.p[1] = outer;
                sm.p[2] = inner;
                g_ops.push_back(sm);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "avg_pool" || c.op_name == "max_pool") {
            std::string xn = get_arg(c, "x");
            if (tid_map.find(xn) == tid_map.end()) { fail_reason = "pool missing x"; return false; }
            const auto &xsh = symtab[xn].shape;
            auto xd4 = normalize_dims4(xsh);
            uint32_t ptype = (c.op_name == "max_pool") ? X1E_NPU_POOL_MAX : X1E_NPU_POOL_AVG;
            uint32_t kh = xd4[2], kw = xd4[3], sh = 1u, sw = 1u, ph = 0u, pw = 0u;
            if (symtab.count(get_arg(c, "kernel_sizes"))) {
                const auto &kv = symtab[get_arg(c, "kernel_sizes")].const_i64;
                if (kv.size() == 1) { kh = 1u; kw = (uint32_t)kv[0]; }
                else if (kv.size() >= 2) { kh = (uint32_t)kv[0]; kw = (uint32_t)kv[1]; }
            }
            if (symtab.count(get_arg(c, "strides"))) {
                const auto &sv = symtab[get_arg(c, "strides")].const_i64;
                if (sv.size() == 1) { sw = (uint32_t)sv[0]; }
                else if (sv.size() >= 2) { sh = (uint32_t)sv[0]; sw = (uint32_t)sv[1]; }
            }
            uint32_t pt = 0u, pb = 0u, pl = 0u, pr = 0u;
            std::string pad_t = symtab.count(get_arg(c, "pad_type")) ? symtab[get_arg(c, "pad_type")].str_val : "valid";
            bool ceil_m = symtab.count(get_arg(c, "ceil_mode")) && !symtab[get_arg(c, "ceil_mode")].const_i64.empty()
                          && symtab[get_arg(c, "ceil_mode")].const_i64[0] != 0;
            if (pad_t == "same") {
                uint32_t Ho = (xd4[2] + sh - 1u) / sh, Wo = (xd4[3] + sw - 1u) / sw;
                uint32_t pht = ((Ho - 1u) * sh + kh > xd4[2]) ? ((Ho - 1u) * sh + kh - xd4[2]) : 0u;
                uint32_t pwt = ((Wo - 1u) * sw + kw > xd4[3]) ? ((Wo - 1u) * sw + kw - xd4[3]) : 0u;
                pt = pht >> 1; pb = pht - pt;
                pl = pwt >> 1; pr = pwt - pl;
            } else {
                if (symtab.count(get_arg(c, "pad"))) {
                    const auto &pv = symtab[get_arg(c, "pad")].const_i64;
                    if (pv.size() == 2) { pl = (uint32_t)pv[0]; pr = (uint32_t)pv[1]; }
                    else if (pv.size() >= 4) { pt = (uint32_t)pv[0]; pb = (uint32_t)pv[1]; pl = (uint32_t)pv[2]; pr = (uint32_t)pv[3]; }
                }
                if (ceil_m) {
                    uint32_t Ho_c = (xd4[2] + pt + pb - kh + sh - 1u) / sh + 1u;
                    uint32_t Wo_c = (xd4[3] + pl + pr - kw + sw - 1u) / sw + 1u;
                    uint32_t need_h = (Ho_c > 0u) ? ((Ho_c - 1u) * sh + kh) : kh;
                    uint32_t need_w = (Wo_c > 0u) ? ((Wo_c - 1u) * sw + kw) : kw;
                    if (need_h > xd4[2] + pt + pb) pb += need_h - (xd4[2] + pt + pb);
                    if (need_w > xd4[3] + pl + pr) pr += need_w - (xd4[3] + pl + pr);
                }
            }
            uint16_t x_tid = tid_map[xn];
            if ((pt != pb || pl != pr) && xsh.size() <= 4) {
                std::vector<uint32_t> pad_sh;
                if (xsh.size() == 3) pad_sh = { xd4[0], xd4[1], xd4[3] + pl + pr };
                else pad_sh = { xd4[0], xd4[1], xd4[2] + pt + pb, xd4[3] + pl + pr };
                uint16_t pad_oid = alloc_interm(xn + "_ppad_" + std::to_string(ci), pad_sh, (int)ci);
                float pad_val = (ptype == X1E_NPU_POOL_MAX) ? -65504.0f : 0.0f;
                uint32_t pad_bits = 0u; memcpy(&pad_bits, &pad_val, 4u);
                x1e_npu_graph_op_t pop = {};
                pop.opcode = X1E_NPU_GOP_PAD; pop.n_inputs = 1u; pop.in[0] = x_tid; pop.out = pad_oid;
                pop.p[0] = X1E_NPU_PAD_CONST; pop.p[1] = pad_bits;
                for (int k = 0; k < 4; ++k) pop.p[2 + k] = xd4[k];
                pop.p[6] = 0u; pop.p[7] = 0u; pop.p[8] = pt; pop.p[9] = pl;
                g_ops.push_back(pop);
                x_tid = pad_oid;
                xd4[2] += pt + pb;
                xd4[3] += pl + pr;
                ph = 0u; pw = 0u;
            } else {
                ph = pt; pw = pl;
            }
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_POOL; op.n_inputs = 1u; op.in[0] = x_tid; op.out = oid;
            op.p[0] = ptype; op.p[1] = xd4[0]; op.p[2] = xd4[1];
            op.p[3] = xd4[2]; op.p[4] = xd4[3]; op.p[5] = kh; op.p[6] = kw;
            op.p[7] = sh; op.p[8] = sw; op.p[9] = ph; op.p[10] = pw;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "upsample_nearest_neighbor" || c.op_name == "resize_bilinear" || c.op_name == "upsample_bilinear") {
            std::string xn = get_arg(c, "x");
            if (tid_map.find(xn) == tid_map.end()) { fail_reason = "resize missing x"; return false; }
            auto xd4 = normalize_dims4(symtab[xn].shape);
            auto od4 = normalize_dims4(c.out_shape);
            uint32_t align_c = 0u;
            std::string ac_arg = get_arg(c, "align_corners");
            if (!ac_arg.empty() && symtab.count(ac_arg) && !symtab[ac_arg].const_i64.empty() && symtab[ac_arg].const_i64[0] != 0)
                align_c = 1u;
            std::string sm_arg = get_arg(c, "sampling_mode");
            if (!sm_arg.empty() && symtab.count(sm_arg) &&
                (symtab[sm_arg].str_val == "STRICT_ALIGN_CORNERS" || symtab[sm_arg].str_val == "ALIGN_CORNERS"))
                align_c = 1u;
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_RESIZE; op.n_inputs = 1u; op.in[0] = tid_map[xn]; op.out = oid;
            op.p[0] = (c.op_name == "upsample_nearest_neighbor") ? 1u : 0u;
            op.p[1] = xd4[0]; op.p[2] = xd4[1];
            op.p[3] = xd4[2]; op.p[4] = xd4[3]; op.p[5] = od4[2]; op.p[6] = od4[3];
            op.p[7] = align_c;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "concat") {
            std::string vs = get_arg(c, "values");
            if (!vs.empty() && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
            auto parts = split_top_level(vs, ',');
            if (parts.empty()) { fail_reason = "concat arity"; return false; }
            int64_t axis = 1;
            if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                axis = symtab[get_arg(c, "axis")].const_i64[0];
            if (axis < 0) axis += (int64_t)c.out_shape.size();
            uint32_t outer = 1u, inner = 1u;
            for (int64_t i = 0; i < axis && i < (int64_t)c.out_shape.size(); ++i) outer *= c.out_shape[(size_t)i];
            for (int64_t i = axis + 1; i < (int64_t)c.out_shape.size(); ++i) inner *= c.out_shape[(size_t)i];

            std::vector<uint16_t> cur_tids;
            std::vector<uint32_t> cur_axs;
            for (const auto &pt : parts) {
                int tt = get_or_upload_const(pt);
                if (tt < 0 || !symtab.count(pt) || (size_t)axis >= symtab[pt].shape.size()) {
                    fail_reason = "concat missing tensor";
                    return false;
                }
                cur_tids.push_back((uint16_t)tt);
                cur_axs.push_back(symtab[pt].shape[(size_t)axis]);
            }
            size_t stage = 0u;
            while (cur_tids.size() > 4u) {
                std::vector<uint16_t> next_tids;
                std::vector<uint32_t> next_axs;
                for (size_t pos = 0; pos < cur_tids.size(); ) {
                    size_t take = std::min<size_t>(4u, cur_tids.size() - pos);
                    if (take == 1u) {
                        next_tids.push_back(cur_tids[pos]);
                        next_axs.push_back(cur_axs[pos]);
                        pos += 1u;
                        continue;
                    }
                    uint32_t sum_ax = 0u;
                    for (size_t k = 0; k < take; ++k) sum_ax += cur_axs[pos + k];
                    std::vector<uint32_t> ish = c.out_shape;
                    ish[(size_t)axis] = sum_ax;
                    uint16_t mid = alloc_interm(c.out_name + "_cat" + std::to_string(stage++), ish, (int)ci);
                    x1e_npu_graph_op_t op = {};
                    op.opcode = X1E_NPU_GOP_CONCAT;
                    op.n_inputs = (uint8_t)take;
                    for (size_t k = 0; k < take; ++k) op.in[k] = cur_tids[pos + k];
                    op.out = mid;
                    op.p[0] = (uint32_t)axis; op.p[1] = outer; op.p[2] = inner;
                    g_ops.push_back(op);
                    next_tids.push_back(mid);
                    next_axs.push_back(sum_ax);
                    pos += take;
                }
                cur_tids.swap(next_tids);
                cur_axs.swap(next_axs);
            }
            if (cur_tids.size() <= 4u && cat_parent_tid.count(c.out_name)) {
                uint16_t pid = cat_parent_tid[c.out_name];
                tid_map[c.out_name] = pid;
                uint32_t c_off = 0u;
                bool all_inplace = (outer == 1u);
                for (size_t k = 0; k < cur_tids.size() && all_inplace; ++k) {
                    const auto &tk = g_tensors[cur_tids[k]];
                    const auto &tp = g_tensors[pid];
                    uint32_t exp_off = tp.byte_offset + c_off * inner * 2u;
                    if (tk.dtype != tp.dtype || tk.loc != tp.loc || tk.ext_idx != tp.ext_idx || tk.byte_offset != exp_off) {
                        all_inplace = false;
                    }
                    c_off += cur_axs[k];
                }
                if (!all_inplace) {
                    x1e_npu_graph_op_t op = {};
                    op.opcode = X1E_NPU_GOP_CONCAT;
                    op.n_inputs = (uint8_t)cur_tids.size();
                    for (size_t k = 0; k < cur_tids.size(); ++k) op.in[k] = cur_tids[k];
                    op.out = pid;
                    op.p[0] = (uint32_t)axis; op.p[1] = outer; op.p[2] = inner;
                    g_ops.push_back(op);
                }
            } else {
                uint16_t oid = alloc_interm(c.out_name, c.out_shape);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_CONCAT;
                op.n_inputs = (uint8_t)cur_tids.size();
                for (size_t k = 0; k < cur_tids.size(); ++k) op.in[k] = cur_tids[k];
                op.out = oid;
                op.p[0] = (uint32_t)axis; op.p[1] = outer; op.p[2] = inner;
                g_ops.push_back(op);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "tensor_buffer_to_tensor") {
            std::string xn = get_arg(c, "input");
            if (xn.empty()) xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = c.op_name + " missing input"; return false; }
            const auto &in_mt = symtab[xn];
            if (!in_mt.buf_shape.empty() && in_mt.buf_shape != c.out_shape &&
                in_mt.buf_shape.size() <= 4 && c.out_shape.size() <= 4) {
                auto id4 = normalize_dims4(in_mt.buf_shape);
                uint16_t oid = alloc_interm(c.out_name, c.out_shape);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_SLICE;
                op.n_inputs = 1u;
                op.in[0] = (uint16_t)tx;
                op.out = oid;
                for (int k = 0; k < 4; ++k) {
                    op.p[k] = id4[k];
                    op.p[4 + k] = 0u;
                    op.p[8 + k] = 1u;
                }
                g_ops.push_back(op);
            } else {
                bind_alias(c.out_name, (uint16_t)tx);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "tensor_to_tensor_buffer") {
            std::string xn = get_arg(c, "input");
            if (xn.empty()) xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = c.op_name + " missing input"; return false; }
            std::vector<uint32_t> out_bsh;
            uint32_t out_belms = 0u;
            if (compute_strided_buf_shape(c.out_shape, c.out_strides, out_bsh, out_belms) &&
                c.out_shape.size() <= 4 && out_bsh.size() <= 4) {
                auto id4 = normalize_dims4(c.out_shape);
                uint16_t oid = alloc_interm(c.out_name, out_bsh);
                symtab[c.out_name].shape = out_bsh;
                symtab[c.out_name].buf_shape = out_bsh;
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_PAD;
                op.n_inputs = 1u;
                op.in[0] = (uint16_t)tx;
                op.out = oid;
                op.p[0] = X1E_NPU_PAD_CONST;
                op.p[1] = 0u;
                for (int k = 0; k < 4; ++k) {
                    op.p[2 + k] = id4[k];
                    op.p[6 + k] = 0u;
                }
                g_ops.push_back(op);
            } else {
                bind_alias(c.out_name, (uint16_t)tx);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "transpose") {
            std::string xn = get_arg(c, "x");
            if (tid_map.find(xn) == tid_map.end()) { fail_reason = "transpose missing x"; return false; }
            const auto &pm = symtab[get_arg(c, "perm")].const_i64;
            const auto &ish = symtab[xn].shape;
            if (ish.size() != pm.size() || ish.size() > 4) { fail_reason = "transpose rank"; return false; }
            uint32_t off = 4u - (uint32_t)ish.size();
            uint32_t d4[4] = {1u, 1u, 1u, 1u}, p4[4] = {0u, 1u, 2u, 3u};
            for (size_t i = 0; i < ish.size(); ++i) {
                d4[off + i] = ish[i];
                p4[off + i] = off + (uint32_t)pm[i];
            }
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_TRANSPOSE; op.n_inputs = 1u; op.in[0] = tid_map[xn]; op.out = oid;
            for (int i = 0; i < 4; ++i) { op.p[i] = d4[i]; op.p[4 + i] = p4[i]; }
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        /* Compile-time weight dequantization & palettization ops */
        if (c.op_name == "constexpr_affine_dequantize") {
            MilTensor qt, st_t, zpt, axt;
            if (!resolve_const_tensor(get_arg(c, "quantized_data"), qt) ||
                !resolve_const_tensor(get_arg(c, "scale"), st_t)) {
                fail_reason = "constexpr_affine_dequantize missing const";
                return false;
            }
            const bool has_zp = resolve_const_tensor(get_arg(c, "zero_point"), zpt);
            int64_t ax = 0;
            bool has_ax = false;
            if (resolve_const_tensor(get_arg(c, "axis"), axt) && !axt.const_i64.empty()) {
                ax = axt.const_i64[0];
                if (ax < 0) ax += (int64_t)c.out_shape.size();
                has_ax = true;
            }
            uint32_t nelm = tensor_elms(c.out_shape);
            std::vector<float> outv(nelm);
            size_t rank = c.out_shape.size();
            std::vector<uint32_t> stride_o(rank, 1u);
            for (int k = (int)rank - 2; k >= 0; --k) stride_o[k] = stride_o[k + 1] * c.out_shape[k + 1];
            auto sample_param = [&](const MilTensor &pt, uint32_t idx) -> float {
                const auto &pv = pt.const_f32;
                if (pv.empty()) return 0.0f;
                if (pv.size() == 1u) return pv[0];
                if (pt.shape.size() == rank) {
                    size_t pidx = 0;
                    for (size_t k = 0; k < rank; ++k) {
                        uint32_t ck = (idx / stride_o[k]) % c.out_shape[k];
                        uint32_t pk = (pt.shape[k] == 1u) ? 0u : ((ck * pt.shape[k]) / c.out_shape[k]);
                        pidx = pidx * pt.shape[k] + pk;
                    }
                    return (pidx < pv.size()) ? pv[pidx] : 0.0f;
                }
                if (has_ax && ax >= 0 && (size_t)ax < rank) {
                    uint32_t c_ax = (idx / stride_o[(size_t)ax]) % c.out_shape[(size_t)ax];
                    return (c_ax < pv.size()) ? pv[c_ax] : 0.0f;
                }
                return pv[idx % pv.size()];
            };
            for (uint32_t i = 0; i < nelm; ++i) {
                float qv = (i < qt.const_f32.size()) ? qt.const_f32[i] : (float)qt.const_i64[i];
                float sc = sample_param(st_t, i);
                float zp = has_zp ? sample_param(zpt, i) : 0.0f;
                outv[i] = (qv - zp) * sc;
            }
            MilTensor &om = symtab[c.out_name];
            om.is_const = true;
            om.const_f32 = std::move(outv);
            om.shape = c.out_shape;
            continue;
        }

        if (c.op_name == "constexpr_blockwise_shift_scale") {
            MilTensor dt, sct, oft;
            if (!resolve_const_tensor(get_arg(c, "data"), dt) ||
                !resolve_const_tensor(get_arg(c, "scale"), sct)) {
                fail_reason = "constexpr_blockwise_shift_scale missing const";
                return false;
            }
            const bool has_off = resolve_const_tensor(get_arg(c, "offset"), oft);
            uint32_t nelm = tensor_elms(c.out_shape);
            size_t rank = c.out_shape.size();
            std::vector<uint32_t> stride_o(rank, 1u);
            for (int k = (int)rank - 2; k >= 0; --k) stride_o[k] = stride_o[k + 1] * c.out_shape[k + 1];
            auto block_idx = [&](const MilTensor &pt, uint32_t idx) -> size_t {
                if (pt.const_f32.size() <= 1u) return 0u;
                if (pt.shape.size() != rank) return idx % pt.const_f32.size();
                size_t pidx = 0;
                for (size_t k = 0; k < rank; ++k) {
                    uint32_t ck = (idx / stride_o[k]) % c.out_shape[k];
                    uint32_t pk = (pt.shape[k] == 1u) ? 0u : ((ck * pt.shape[k]) / c.out_shape[k]);
                    pidx = pidx * pt.shape[k] + pk;
                }
                return std::min(pidx, pt.const_f32.size() - 1u);
            };
            std::vector<float> outv(nelm);
            for (uint32_t i = 0; i < nelm; ++i) {
                float dv = (i < dt.const_f32.size()) ? dt.const_f32[i] : 0.0f;
                float sc = sct.const_f32[block_idx(sct, i)];
                float ov = has_off ? oft.const_f32[block_idx(oft, i)] : 0.0f;
                outv[i] = (dv - ov) * sc;
            }
            MilTensor &om = symtab[c.out_name];
            om.is_const = true;
            om.const_f32 = std::move(outv);
            om.shape = c.out_shape;
            continue;
        }

        if (c.op_name == "constexpr_lut_to_dense") {
            MilTensor it_t, lt;
            if (!resolve_const_tensor(get_arg(c, "indices"), it_t) ||
                !resolve_const_tensor(get_arg(c, "lut"), lt)) {
                fail_reason = "constexpr_lut_to_dense missing const";
                return false;
            }
            uint32_t nelm = tensor_elms(c.out_shape);
            size_t rank = c.out_shape.size();
            std::vector<uint32_t> stride_o(rank, 1u);
            for (int k = (int)rank - 2; k >= 0; --k) stride_o[k] = stride_o[k + 1] * c.out_shape[k + 1];
            std::vector<float> outv(nelm);
            if (lt.shape.size() >= rank + 2 && lt.shape[rank] > 0) {
                uint32_t n_cent = lt.shape[rank], vec_len = lt.shape[rank + 1] ? lt.shape[rank + 1] : 1u;
                for (uint32_t i = 0; i < nelm; ++i) {
                    size_t grp = 0;
                    for (size_t k = 0; k < rank; ++k) {
                        uint32_t ck = (i / stride_o[k]) % c.out_shape[k];
                        uint32_t gk = (lt.shape[k] == 1u) ? 0u : ((ck * lt.shape[k]) / c.out_shape[k]);
                        grp = grp * lt.shape[k] + gk;
                    }
                    int64_t ci_v = !it_t.const_i64.empty() ? it_t.const_i64[i] : (int64_t)llroundf(it_t.const_f32[i]);
                    if (ci_v < 0) ci_v = 0;
                    if ((uint32_t)ci_v >= n_cent) ci_v = (int64_t)n_cent - 1;
                    size_t lidx = (grp * n_cent + (size_t)ci_v) * vec_len;
                    outv[i] = (lidx < lt.const_f32.size()) ? lt.const_f32[lidx] : 0.0f;
                }
            } else {
                size_t klen = lt.const_f32.size();
                for (uint32_t i = 0; i < nelm; ++i) {
                    int64_t ci_v = !it_t.const_i64.empty() ? it_t.const_i64[i] : (int64_t)llroundf(it_t.const_f32[i]);
                    if (ci_v < 0) ci_v = 0;
                    if ((size_t)ci_v >= klen) ci_v = (int64_t)klen - 1;
                    outv[i] = klen ? lt.const_f32[(size_t)ci_v] : 0.0f;
                }
            }
            MilTensor &om = symtab[c.out_name];
            om.is_const = true;
            om.const_f32 = std::move(outv);
            om.shape = c.out_shape;
            continue;
        }

        if (c.op_name == "square") {
            std::string xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = "square missing x"; return false; }
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_BINARY_EW;
            op.n_inputs = 2u; op.in[0] = (uint16_t)tx; op.in[1] = (uint16_t)tx; op.out = oid;
            op.p[0] = X1E_NPU_BIN_MUL;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "clip") {
            std::string xn = get_arg(c, "x"), an = get_arg(c, "alpha"), bn = get_arg(c, "beta");
            int tx = get_or_upload_const(xn), ta = get_or_upload_const(an), tb = get_or_upload_const(bn);
            if (tx < 0 || ta < 0 || tb < 0) { fail_reason = "clip missing arg"; return false; }
            uint32_t elms_o = tensor_elms(c.out_shape);
            uint32_t elms_a = symtab.count(an) ? tensor_elms(symtab[an].shape) : 1u;
            uint32_t elms_b = symtab.count(bn) ? tensor_elms(symtab[bn].shape) : 1u;
            uint16_t tmp_id = alloc_interm(c.out_name + "_clip_lo", c.out_shape, (int)ci);
            x1e_npu_graph_op_t op1 = {};
            op1.opcode = X1E_NPU_GOP_BINARY_EW;
            op1.n_inputs = 2u; op1.in[0] = (uint16_t)tx; op1.in[1] = (uint16_t)ta; op1.out = tmp_id;
            op1.p[0] = X1E_NPU_BIN_MAX; op1.p[1] = (elms_a == 1u && elms_o > 1u) ? 1u : 0u;
            g_ops.push_back(op1);

            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op2 = {};
            op2.opcode = X1E_NPU_GOP_BINARY_EW;
            op2.n_inputs = 2u; op2.in[0] = tmp_id; op2.in[1] = (uint16_t)tb; op2.out = oid;
            op2.p[0] = X1E_NPU_BIN_MIN; op2.p[1] = (elms_b == 1u && elms_o > 1u) ? 1u : 0u;
            g_ops.push_back(op2);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "einsum") {
            std::string eq_nm = get_arg(c, "equation");
            std::string vs = get_arg(c, "values");
            if (!vs.empty() && vs.front() == '(' && vs.back() == ')') vs = vs.substr(1, vs.size() - 2);
            auto parts = split_top_level(vs, ',');
            if (parts.size() != 2 || !symtab.count(eq_nm)) { fail_reason = "einsum args unsupported"; return false; }
            std::string eq = symtab[eq_nm].str_val;
            auto strip_ws = [](std::string s) {
                s.erase(std::remove_if(s.begin(), s.end(), ::isspace), s.end());
                return s;
            };
            eq = strip_ws(eq);
            size_t arrow_p = eq.find("->"), comma_p = eq.find(',');
            if (comma_p == std::string::npos || arrow_p == std::string::npos || comma_p > arrow_p) {
                fail_reason = "einsum bad equation";
                return false;
            }
            std::string l0 = eq.substr(0, comma_p);
            std::string l1 = eq.substr(comma_p + 1, arrow_p - comma_p - 1);
            std::string rhs_s = eq.substr(arrow_p + 2);
            int ta_id = get_or_upload_const(parts[0]), tb_id = get_or_upload_const(parts[1]);
            if (ta_id < 0 || tb_id < 0) { fail_reason = "einsum missing input"; return false; }
            const auto &sh0 = symtab[parts[0]].shape, &sh1 = symtab[parts[1]].shape;
            if (l0.size() != sh0.size() || l1.size() != sh1.size() || rhs_s.size() != c.out_shape.size() ||
                sh0.size() > 4 || sh1.size() > 4 || c.out_shape.size() > 4) {
                fail_reason = "einsum rank mismatch or >4";
                return false;
            }
            auto has_c = [](const std::string &s, char ch) { return s.find(ch) != std::string::npos; };
            std::string bc, mc, nc, kc;
            std::unordered_map<char, uint32_t> ch_dim;
            for (size_t i = 0; i < l0.size(); ++i) ch_dim[l0[i]] = sh0[i];
            for (size_t i = 0; i < l1.size(); ++i) ch_dim[l1[i]] = sh1[i];
            for (char ch : rhs_s) {
                bool in0 = has_c(l0, ch), in1 = has_c(l1, ch);
                if (in0 && in1) bc.push_back(ch);
                else if (in0) mc.push_back(ch);
                else if (in1) nc.push_back(ch);
                else { fail_reason = "einsum broadcast char"; return false; }
            }
            for (char ch : l0) if (has_c(l1, ch) && !has_c(rhs_s, ch)) kc.push_back(ch);
            if (kc.empty()) { fail_reason = "einsum outer product unsupported"; return false; }

            auto emit_perm = [&](uint16_t src_tid, const std::vector<uint32_t> &ish,
                                 const std::string &src_lbl, const std::string &dst_lbl,
                                 const std::string &tag, std::vector<uint32_t> &out_sh_vec) -> uint16_t {
                out_sh_vec.resize(dst_lbl.size());
                for (size_t i = 0; i < dst_lbl.size(); ++i) out_sh_vec[i] = ch_dim[dst_lbl[i]];
                if (src_lbl == dst_lbl) return src_tid;
                uint32_t off = 4u - (uint32_t)ish.size();
                uint32_t d4[4] = {1u,1u,1u,1u}, p4[4] = {0u,1u,2u,3u};
                for (size_t i = 0; i < ish.size(); ++i) {
                    d4[off + i] = ish[i];
                    size_t pos = src_lbl.find(dst_lbl[i]);
                    p4[off + i] = off + (uint32_t)pos;
                }
                uint16_t tid_p = alloc_interm(tag.empty() ? c.out_name : (c.out_name + tag), out_sh_vec,
                                              tag.empty() ? -1 : (int)ci);
                x1e_npu_graph_op_t tp = {};
                tp.opcode = X1E_NPU_GOP_TRANSPOSE; tp.n_inputs = 1u; tp.in[0] = src_tid; tp.out = tid_p;
                for (int i = 0; i < 4; ++i) { tp.p[i] = d4[i]; tp.p[4 + i] = p4[i]; }
                g_ops.push_back(tp);
                return tid_p;
            };
            std::string want_a = bc + mc + kc, want_b = bc + kc + nc, want_c = bc + mc + nc;
            std::vector<uint32_t> ash_p, bsh_p, csh_p;
            uint16_t pa = emit_perm((uint16_t)ta_id, sh0, l0, want_a, "_ea", ash_p);
            uint16_t pb = emit_perm((uint16_t)tb_id, sh1, l1, want_b, "_eb", bsh_p);
            for (char ch : want_c) csh_p.push_back(ch_dim[ch]);
            uint32_t Bp = 1u, Mp = 1u, Np = 1u, Kp = 1u;
            for (char ch : bc) Bp *= ch_dim[ch];
            for (char ch : mc) Mp *= ch_dim[ch];
            for (char ch : nc) Np *= ch_dim[ch];
            for (char ch : kc) Kp *= ch_dim[ch];
            bool direct_out = (want_c == rhs_s);
            uint16_t mm_out = direct_out ? alloc_interm(c.out_name, c.out_shape)
                                         : alloc_interm(c.out_name + "_emm", csh_p, (int)ci);
            x1e_npu_graph_op_t mop = {};
            mop.opcode = X1E_NPU_GOP_MATMUL_BATCH; mop.n_inputs = 2u; mop.in[0] = pa; mop.in[1] = pb; mop.out = mm_out;
            mop.p[0] = Bp; mop.p[1] = Mp; mop.p[2] = Np; mop.p[3] = Kp;
            g_ops.push_back(mop);
            if (!direct_out) {
                std::vector<uint32_t> final_sh;
                uint16_t pf = emit_perm(mm_out, csh_p, want_c, rhs_s, "", final_sh);
                bind_alias(c.out_name, pf);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "slice_by_index") {
            std::string xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = "slice_by_index missing x"; return false; }
            const auto &xsh = symtab[xn].shape;
            size_t R = xsh.size();
            if (R > 4 || !symtab.count(get_arg(c, "begin")) || !symtab.count(get_arg(c, "end"))) {
                fail_reason = "slice_by_index bad rank/args";
                return false;
            }
            const auto &bv = symtab[get_arg(c, "begin")].const_i64;
            const auto &ev = symtab[get_arg(c, "end")].const_i64;
            const auto &sv = symtab.count(get_arg(c, "stride")) ? symtab[get_arg(c, "stride")].const_i64 : std::vector<int64_t>{};
            const auto &bm = symtab.count(get_arg(c, "begin_mask")) ? symtab[get_arg(c, "begin_mask")].const_i64 : std::vector<int64_t>{};
            const auto &em = symtab.count(get_arg(c, "end_mask")) ? symtab[get_arg(c, "end_mask")].const_i64 : std::vector<int64_t>{};
            uint32_t off = 4u - (uint32_t)R;
            uint32_t id4[4] = {1u,1u,1u,1u}, b4[4] = {0u,0u,0u,0u}, s4[4] = {1u,1u,1u,1u};
            std::vector<uint32_t> slice_sh(R, 1u);
            for (size_t k = 0; k < R; ++k) {
                int64_t dim = (int64_t)xsh[k];
                int64_t st_v = (k < sv.size() && sv[k] > 0) ? sv[k] : 1;
                int64_t bg_v = (k < bm.size() && bm[k] != 0) ? 0 : (k < bv.size() ? bv[k] : 0);
                int64_t ed_v = (k < em.size() && em[k] != 0) ? dim : (k < ev.size() ? ev[k] : dim);
                if (bg_v < 0) bg_v += dim;
                if (ed_v < 0) ed_v += dim;
                bg_v = std::max<int64_t>(0, std::min<int64_t>(dim, bg_v));
                ed_v = std::max<int64_t>(0, std::min<int64_t>(dim, ed_v));
                int64_t cnt = (ed_v > bg_v) ? ((ed_v - bg_v + st_v - 1) / st_v) : 1;
                id4[off + k] = (uint32_t)dim;
                b4[off + k]  = (uint32_t)bg_v;
                s4[off + k]  = (uint32_t)st_v;
                slice_sh[k]  = (uint32_t)cnt;
            }
            auto od4 = normalize_dims4(slice_sh);
            const auto &stx = g_tensors[(uint16_t)tx];
            bool can_alias = (stx.dtype == X1E_NPU_DTYPE_FP16) && (s4[0] == 1u && s4[1] == 1u && s4[2] == 1u && s4[3] == 1u);
            int k_cut = -1;
            if (can_alias) {
                for (int k = 0; k < 4; ++k) {
                    if (b4[k] != 0u || od4[k] != id4[k]) {
                        if (k_cut < 0) k_cut = k;
                        else { can_alias = false; break; }
                    }
                    if (k_cut >= 0 && k > k_cut && (b4[k] != 0u || od4[k] != id4[k])) { can_alias = false; break; }
                }
                if (k_cut >= 0) {
                    for (int k = 0; k < k_cut; ++k) {
                        if (od4[k] != 1u) { can_alias = false; break; }
                    }
                }
            }
            if (can_alias) {
                uint32_t elms_off = 0u;
                if (k_cut >= 0) {
                    uint32_t inner = 1u;
                    for (int k = k_cut + 1; k < 4; ++k) inner *= id4[k];
                    elms_off = b4[k_cut] * inner;
                }
                x1e_npu_graph_tensor_t vt = stx;
                vt.byte_offset += elms_off * 2u;
                vt.byte_size = tensor_elms(slice_sh) * 2u;
                for (int k = 0; k < 4; ++k) vt.dims[k] = od4[k];
                uint16_t root = alloc_root.count((uint16_t)tx) ? alloc_root[(uint16_t)tx] : (uint16_t)tx;
                uint16_t use_tid = (uint16_t)g_tensors.size();
                g_tensors.push_back(vt);
                alloc_root[use_tid] = root;
                tid_map[c.out_name] = use_tid;
                auto it_a = active_interms.find(root);
                if (it_a != active_interms.end()) {
                    int lu = last_use.count(c.out_name) ? last_use[c.out_name] : 0;
                    if (lu > it_a->second.last_use) it_a->second.last_use = lu;
                }
            } else {
                uint16_t oid = alloc_interm(c.out_name, slice_sh);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_SLICE; op.n_inputs = 1u; op.in[0] = (uint16_t)tx; op.out = oid;
                for (int k = 0; k < 4; ++k) { op.p[k] = id4[k]; op.p[4 + k] = b4[k]; op.p[8 + k] = s4[k]; }
                g_ops.push_back(op);
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "split") {
            std::string xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = "split missing x"; return false; }
            const auto &xsh = symtab[xn].shape;
            size_t R = xsh.size();
            if (R > 4) { fail_reason = "split rank > 4"; return false; }
            int64_t ax = 0;
            if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                ax = symtab[get_arg(c, "axis")].const_i64[0];
            if (ax < 0) ax += (int64_t)R;
            std::vector<MilOutSpec> all_outs;
            all_outs.push_back({ c.out_name, c.out_dtype, c.out_shape, c.out_strides });
            for (const auto &eo : c.extra_outs) all_outs.push_back(eo);
            uint32_t off = 4u - (uint32_t)R;
            uint32_t id4[4] = {1u,1u,1u,1u}, cur_b = 0u;
            for (size_t k = 0; k < R; ++k) id4[off + k] = xsh[k];
            for (const auto &os : all_outs) {
                uint32_t b4[4] = {0u,0u,0u,0u}, s4[4] = {1u,1u,1u,1u};
                b4[off + (size_t)ax] = cur_b;
                uint16_t oid = alloc_interm(os.name, os.shape);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_SLICE; op.n_inputs = 1u; op.in[0] = (uint16_t)tx; op.out = oid;
                for (int k = 0; k < 4; ++k) { op.p[k] = id4[k]; op.p[4 + k] = b4[k]; op.p[8 + k] = s4[k]; }
                g_ops.push_back(op);
                cur_b += ((size_t)ax < os.shape.size()) ? os.shape[(size_t)ax] : 0u;
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "tile") {
            std::string xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = "tile missing x"; return false; }
            auto id4 = normalize_dims4(symtab[xn].shape);
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_TILE; op.n_inputs = 1u; op.in[0] = (uint16_t)tx; op.out = oid;
            for (int k = 0; k < 4; ++k) op.p[k] = id4[k];
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "reduce_max" || c.op_name == "reduce_sum" || c.op_name == "reduce_argmax" ||
            c.op_name == "reduce_log_sum_exp" || c.op_name == "reduce_mean") {
            std::string xn = get_arg(c, "x");
            int tx = get_or_upload_const(xn);
            if (tx < 0) { fail_reason = "reduce missing x"; return false; }
            uint32_t kind = X1E_NPU_RED_MAX;
            if (c.op_name == "reduce_sum") kind = X1E_NPU_RED_SUM;
            else if (c.op_name == "reduce_argmax") kind = X1E_NPU_RED_ARGMAX;
            else if (c.op_name == "reduce_log_sum_exp") kind = X1E_NPU_RED_LOGSUMEXP;
            else if (c.op_name == "reduce_mean") kind = X1E_NPU_RED_MEAN;

            std::vector<uint32_t> cur_sh = symtab[xn].shape;
            size_t R = cur_sh.size();
            std::vector<int64_t> axv;
            if (symtab.count(get_arg(c, "axes"))) axv = symtab[get_arg(c, "axes")].const_i64;
            else if (symtab.count(get_arg(c, "axis"))) axv = symtab[get_arg(c, "axis")].const_i64;
            if (axv.empty()) for (size_t k = 0; k < R; ++k) axv.push_back((int64_t)k);
            for (auto &a : axv) if (a < 0) a += (int64_t)R;
            std::sort(axv.begin(), axv.end());
            axv.erase(std::unique(axv.begin(), axv.end()), axv.end());
            bool contig = !axv.empty();
            for (size_t k = 1; k < axv.size(); ++k) if (axv[k] != axv[k - 1] + 1) contig = false;

            if (contig) {
                uint32_t outer = 1u, red = 1u, inner = 1u;
                for (int64_t k = 0; k < axv.front(); ++k) outer *= cur_sh[(size_t)k];
                for (int64_t a : axv) red *= cur_sh[(size_t)a];
                for (size_t k = (size_t)axv.back() + 1; k < R; ++k) inner *= cur_sh[k];
                uint16_t oid = alloc_interm(c.out_name, c.out_shape);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_REDUCE; op.n_inputs = 1u; op.in[0] = (uint16_t)tx; op.out = oid;
                op.p[0] = kind; op.p[1] = outer; op.p[2] = red; op.p[3] = inner;
                g_ops.push_back(op);
            } else {
                uint16_t cur_t = (uint16_t)tx;
                std::vector<uint32_t> tmp_sh = cur_sh;
                for (int ai = (int)axv.size() - 1; ai >= 0; --ai) {
                    size_t a = (size_t)axv[(size_t)ai];
                    uint32_t outer = 1u, red = tmp_sh[a], inner = 1u;
                    for (size_t k = 0; k < a; ++k) outer *= tmp_sh[k];
                    for (size_t k = a + 1; k < tmp_sh.size(); ++k) inner *= tmp_sh[k];
                    tmp_sh[a] = 1u;
                    bool last = (ai == 0);
                    uint16_t oid = last ? alloc_interm(c.out_name, c.out_shape)
                                        : alloc_interm(c.out_name + "_r" + std::to_string(ai), tmp_sh, (int)ci);
                    x1e_npu_graph_op_t op = {};
                    op.opcode = X1E_NPU_GOP_REDUCE; op.n_inputs = 1u; op.in[0] = cur_t; op.out = oid;
                    op.p[0] = kind; op.p[1] = outer; op.p[2] = red; op.p[3] = inner;
                    g_ops.push_back(op);
                    cur_t = oid;
                }
            }
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "gather") {
            std::string xn = get_arg(c, "x"), idxn = get_arg(c, "indices");
            int tx = get_or_upload_const(xn);
            int tidx = symtab.count(idxn) && symtab[idxn].is_const ? get_or_upload_const_i32(idxn) : get_or_upload_const(idxn);
            if (tx < 0 || tidx < 0) { fail_reason = "gather missing args"; return false; }
            const auto &xsh = symtab[xn].shape, &ish = symtab[idxn].shape;
            int64_t ax = 0, bd = 0;
            if (symtab.count(get_arg(c, "axis")) && !symtab[get_arg(c, "axis")].const_i64.empty())
                ax = symtab[get_arg(c, "axis")].const_i64[0];
            if (ax < 0) ax += (int64_t)xsh.size();
            if (symtab.count(get_arg(c, "batch_dims")) && !symtab[get_arg(c, "batch_dims")].const_i64.empty())
                bd = symtab[get_arg(c, "batch_dims")].const_i64[0];
            uint32_t batch = 1u, outer = 1u, axis_dim = xsh[(size_t)ax], inner = 1u;
            for (int64_t k = 0; k < bd; ++k) batch *= xsh[(size_t)k];
            for (int64_t k = bd; k < ax; ++k) outer *= xsh[(size_t)k];
            for (size_t k = (size_t)ax + 1; k < xsh.size(); ++k) inner *= xsh[k];
            uint32_t K = batch ? (tensor_elms(ish) / batch) : tensor_elms(ish);
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_GATHER; op.n_inputs = 2u;
            op.in[0] = (uint16_t)tx; op.in[1] = (uint16_t)tidx; op.out = oid;
            op.p[0] = outer; op.p[1] = axis_dim; op.p[2] = inner; op.p[3] = K; op.p[4] = batch;
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "greater_equal" || c.op_name == "greater" || c.op_name == "less" ||
            c.op_name == "equal" || c.op_name == "select") {
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_CMP_SELECT;
            if (c.op_name == "select") {
                int tc = get_or_upload_const(get_arg(c, "cond"));
                int ta = get_or_upload_const(get_arg(c, "a"));
                int tb = get_or_upload_const(get_arg(c, "b"));
                if (tc < 0 || ta < 0 || tb < 0) { fail_reason = "select missing args"; return false; }
                op.n_inputs = 3u; op.in[0] = (uint16_t)tc; op.in[1] = (uint16_t)ta; op.in[2] = (uint16_t)tb;
                op.p[0] = X1E_NPU_CMP_SELECT;
            } else {
                int tx = get_or_upload_const(get_arg(c, "x"));
                int ty = get_or_upload_const(get_arg(c, "y"));
                if (tx < 0 || ty < 0) { fail_reason = c.op_name + " missing args"; return false; }
                op.n_inputs = 2u; op.in[0] = (uint16_t)tx; op.in[1] = (uint16_t)ty;
                if (c.op_name == "greater_equal") op.p[0] = X1E_NPU_CMP_GE;
                else if (c.op_name == "greater") op.p[0] = X1E_NPU_CMP_GT;
                else if (c.op_name == "less") op.p[0] = X1E_NPU_CMP_LT;
                else op.p[0] = X1E_NPU_CMP_EQ;
            }
            op.out = alloc_interm(c.out_name, c.out_shape);
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        if (c.op_name == "pad") {
            std::string xn = get_arg(c, "x"), pn = get_arg(c, "pad");
            int tx = get_or_upload_const(xn);
            if (tx < 0 || !symtab.count(pn)) { fail_reason = "pad missing args"; return false; }
            const auto &xsh = symtab[xn].shape;
            const auto &pv = symtab[pn].const_i64;
            if (xsh.size() > 4 || pv.size() < 2) { fail_reason = "pad rank/vec"; return false; }
            std::string mstr = symtab.count(get_arg(c, "mode")) ? symtab[get_arg(c, "mode")].str_val : "constant";
            uint32_t pmode = X1E_NPU_PAD_CONST;
            if (mstr == "reflect") pmode = X1E_NPU_PAD_REFLECT;
            else if (mstr == "replicate") pmode = X1E_NPU_PAD_REPLICATE;
            float cval = 0.0f;
            std::string cvn = get_arg(c, "constant_val");
            if (!cvn.empty() && symtab.count(cvn) && !symtab[cvn].const_f32.empty()) cval = symtab[cvn].const_f32[0];
            uint32_t cbits = 0u; memcpy(&cbits, &cval, 4u);
            auto id4 = normalize_dims4(xsh);
            uint32_t pb[4] = {0u,0u,0u,0u};
            size_t n_padded_axes = pv.size() / 2u;
            size_t off = 4u - std::min<size_t>(4u, n_padded_axes);
            for (size_t k = 0; k < n_padded_axes && off + k < 4u; ++k) pb[off + k] = (uint32_t)pv[2u * k];
            uint16_t oid = alloc_interm(c.out_name, c.out_shape);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_PAD; op.n_inputs = 1u; op.in[0] = (uint16_t)tx; op.out = oid;
            op.p[0] = pmode; op.p[1] = cbits;
            for (int k = 0; k < 4; ++k) { op.p[2 + k] = id4[k]; op.p[6 + k] = pb[k]; }
            g_ops.push_back(op);
            reclaim_interms_at((int)ci);
            continue;
        }

        fail_reason = "unsupported op: " + c.op_name;
        return false;
    }

    if (g_ops.empty()) { fail_reason = "empty compiled ops"; return false; }

    /* Finalize return outputs: each output binds to independent ext_idx = 3 + n_in + out_idx, byte_off = 0 */
    for (size_t out_idx = 0; out_idx < return_names.size(); ++out_idx) {
        const auto &rn = return_names[out_idx];
        auto it_t = tid_map.find(rn);
        if (it_t == tid_map.end()) { fail_reason = "missing return tensor " + rn; return false; }
        uint16_t src_tid = it_t->second;
        uint32_t out_ext = (uint32_t)(3u + out_proc.inputs.size() + out_idx);
        RuntimeTensorDesc rd;
        rd.name = rn;
        rd.dtype = symtab[rn].dtype;
        rd.shape = symtab[rn].shape;
        rd.elms = tensor_elms(rd.shape);
        rd.byte_off = 0u;
        rd.byte_size = rd.elms * 2u;

        if (is_e5_ane_mil && symtab[rn].buf_shape.empty() && rd.dtype != "pixel_buffer_bgra8" &&
            rd.shape.size() >= 2 && (rd.shape.back() & 31u) != 0u) {
            std::vector<uint32_t> pad_sh = rd.shape;
            pad_sh.back() = (rd.shape.back() + 31u) & ~31u;
            auto id4 = normalize_dims4(rd.shape);
            auto pd4 = normalize_dims4(pad_sh);
            uint32_t pad_bytes = tensor_elms(pad_sh) * 2u;

            x1e_npu_graph_tensor_t ot = {};
            ot.loc = X1E_NPU_TLOC_EXT_BUF;
            ot.dtype = g_tensors[src_tid].dtype;
            ot.ext_idx = out_ext;
            ot.byte_offset = 0u;
            ot.byte_size = pad_bytes;
            for (int k = 0; k < 4; ++k) ot.dims[k] = pd4[k];
            uint16_t new_out = (uint16_t)g_tensors.size();
            g_tensors.push_back(ot);

            x1e_npu_graph_op_t pop = {};
            pop.opcode = X1E_NPU_GOP_PAD;
            pop.n_inputs = 1u;
            pop.in[0] = src_tid;
            pop.out = new_out;
            pop.p[0] = X1E_NPU_PAD_CONST;
            pop.p[1] = 0u;
            for (int k = 0; k < 4; ++k) {
                pop.p[2 + k] = id4[k];
                pop.p[6 + k] = 0u;
            }
            g_ops.push_back(pop);

            rd.shape = pad_sh;
            rd.elms = tensor_elms(pad_sh);
            rd.byte_size = pad_bytes;
            out_proc.total_out_bytes += (rd.byte_size + 127u) & ~127u;
            out_proc.outputs.push_back(rd);
            continue;
        }

        const uint32_t out_lw = (rd.shape.size() >= 2u) ? rd.shape.back() : 0u;
        const uint32_t out_rows = (out_lw > 0u) ? (rd.elms / out_lw) : 0u;
        if (rd.dtype != "pixel_buffer_bgra8" && out_rows > 1u && out_lw > 0u && ((out_lw * 2u) % 64u) != 0u) {
            rd.dsp_handles_bpr64 = true;
        }
        out_proc.total_out_bytes += (rd.byte_size + 127u) & ~127u;
        out_proc.outputs.push_back(rd);

        /* Rewrite last producer only if still VTCM/ext_scratch and never read later */
        bool rewrote = false;
        bool can_rewrite_loc = !rd.dsp_handles_bpr64 &&
                               ((g_tensors[src_tid].loc == X1E_NPU_TLOC_VTCM_ARENA) ||
                                (g_tensors[src_tid].loc == X1E_NPU_TLOC_EXT_BUF && g_tensors[src_tid].ext_idx == 2u));
        if (can_rewrite_loc) {
            for (int oi = (int)g_ops.size() - 1; oi >= 0; --oi) {
                if (g_ops[oi].out == src_tid) {
                    bool used_later = false;
                    for (size_t oj = (size_t)oi + 1; oj < g_ops.size(); ++oj) {
                        for (int k = 0; k < g_ops[oj].n_inputs; ++k)
                            if (g_ops[oj].in[k] == src_tid) used_later = true;
                    }
                    if (!used_later) {
                        g_tensors[src_tid].loc = X1E_NPU_TLOC_EXT_BUF;
                        g_tensors[src_tid].ext_idx = out_ext;
                        g_tensors[src_tid].byte_offset = 0u;
                        rewrote = true;
                    }
                    break;
                }
            }
        }
        if (!rewrote) {
            x1e_npu_graph_tensor_t ot = g_tensors[src_tid];
            ot.loc = X1E_NPU_TLOC_EXT_BUF; ot.ext_idx = out_ext; ot.byte_offset = 0u; ot.byte_size = rd.byte_size;
            uint16_t new_out = (uint16_t)g_tensors.size();
            g_tensors.push_back(ot);
            x1e_npu_graph_op_t cpy = {};
            cpy.opcode = X1E_NPU_GOP_RESHAPE_CPY; cpy.n_inputs = 1u; cpy.in[0] = src_tid; cpy.out = new_out;
            if (rd.dsp_handles_bpr64) {
                cpy.flags = X1E_NPU_CPY_FLAG_BPR64_PACK;
                cpy.p[0] = out_rows;
                cpy.p[1] = out_lw * 2u;
                cpy.p[2] = ((out_lw * 2u) + 63u) & ~63u;
            }
            g_ops.push_back(cpy);
        }
    }

    /* Wave 10 Stage 1: Tile-Native (HMX_TILE_NC) cross-layer layout propagation pass.
     * Eliminates packB + unpack between consecutive HMX 1x1 convs, elemwise/SE ops, unary, and global_avg. */
    {
        const char *tn_env = getenv("X1E_ANE_TILE_NATIVE");
        const bool tn_on = (!tn_env || atoi(tn_env) != 0);
        if (tn_on && !g_tensors.empty() && !g_ops.empty()) {
            const size_t nT = g_tensors.size();
            std::vector<uint8_t> mode(nT, 0u);
            std::vector<int> prod_op(nT, -1);
            std::vector<int> prod_cnt(nT, 0);
            std::vector<std::vector<int>> cons_ops(nT);
            for (int oi = 0; oi < (int)g_ops.size(); ++oi) {
                const auto &op = g_ops[(size_t)oi];
                if (op.out < nT) { prod_op[op.out] = oi; prod_cnt[op.out]++; }
                for (uint16_t k = 0; k < op.n_inputs; ++k) {
                    if (op.in[k] < nT) cons_ops[op.in[k]].push_back(oi);
                }
            }
            auto is_zero_preserving_act = [](uint32_t act) {
                return act == X1E_NPU_ACT_NONE || act == X1E_NPU_ACT_RELU || act == X1E_NPU_ACT_RELU6 ||
                       act == X1E_NPU_ACT_SILU || act == X1E_NPU_ACT_GELU || act == X1E_NPU_ACT_HARDSWISH ||
                       act == X1E_NPU_ACT_TANH || act == X1E_NPU_ACT_NEG || act == X1E_NPU_ACT_ABS ||
                       act == X1E_NPU_ACT_SQRT;
            };
            auto is_1x1_hmx_conv = [](const x1e_npu_graph_op_t &op) {
                return op.opcode == X1E_NPU_GOP_CONV2D_F16 &&
                       op.p[0] == 1u && op.p[1] <= 2048u && op.p[4] <= 2048u &&
                       op.p[5] == 1u && op.p[6] == 1u && op.p[7] == 1u && op.p[8] == 1u &&
                       op.p[9] == 0u && op.p[10] == 0u && (op.p[11] == 0u || op.p[11] == 1u) &&
                       !(op.flags & (X1E_NPU_FLAG_NHWC | X1E_NPU_CONV_FLAG_QF32 |
                                     X1E_NPU_CONV_FLAG_KW_PADDED | X1E_NPU_GEMM_FLAG_B_PREPACKED));
            };
            auto is_kxk_tile_nc_producer = [](const x1e_npu_graph_op_t &op) {
                if (op.opcode != X1E_NPU_GOP_CONV2D_F16 || op.p[0] != 1u) return false;
                if (op.flags & (X1E_NPU_FLAG_NHWC | X1E_NPU_CONV_FLAG_QF32 | X1E_NPU_GEMM_FLAG_B_PREPACKED)) return false;
                const uint32_t Ci = op.p[1], Hi = op.p[2], Wi = op.p[3];
                const uint32_t Co = op.p[4], kh = op.p[5], kw = op.p[6];
                const uint32_t sh = op.p[7] ? op.p[7] : 1u, sw = op.p[8] ? op.p[8] : 1u;
                const uint32_t ph = op.p[9], pw = op.p[10], g = op.p[11] ? op.p[11] : 1u;
                if (kh == 1u && kw == 1u && sh == 1u && sw == 1u && ph == 0u && pw == 0u) return false;
                if (g == Ci && Ci == Co && kh == 3u && kw == 3u && sh == sw && ph == pw) return false; /* dwconv3 */
                if (g == Ci && Ci == Co && kh == 5u && kw == 5u && sh == sw && (sh == 1u || sh == 2u) && ph == pw && (ph == 0u || ph == 2u)) return false; /* dwconv5 */
                if (g == 1u && Ci <= 4u && kh == 3u && kw == 3u && (sh == 1u || sh == 2u) && (sw == 1u || sw == 2u) && ph <= 1u && pw <= 1u) return false;
                const uint32_t Ho = (Hi + 2u * ph - kh) / sh + 1u;
                const uint32_t Wo = (Wi + 2u * pw - kw) / sw + 1u;
                if (Ho * Wo <= 1u || Wo > 512u) return false;
                if (g > 1u) {
                    const uint32_t ci_g = Ci / g, co_g = Co / g;
                    if (co_g > 128u || ci_g < 4u) return false;
                    uint32_t G = 128u / co_g; if (G > g) G = g; if (G == 0u) G = 1u;
                    const uint32_t Co_blk = G * co_g;
                    if (Co_blk < Co && (Co_blk & 31u) != 0u) return false;
                }
                return true;
            };
            for (size_t tid = 0; tid < nT; ++tid) {
                const auto &t = g_tensors[tid];
                const bool is_interm = (t.loc == X1E_NPU_TLOC_VTCM_ARENA) ||
                                       (t.loc == X1E_NPU_TLOC_EXT_BUF && t.ext_idx == 2u);
                if (!is_interm || t.dtype != X1E_NPU_DTYPE_FP16) continue;
                if (t.dims[0] != 1u || t.dims[1] == 0u || t.dims[2] * t.dims[3] <= 1u) continue;
                if (prod_cnt[tid] != 1 || cons_ops[tid].empty()) continue;
                mode[tid] = 1u;
            }
            const bool ig3_tiles = (getenv("X1E_ANE_NO_IG3_TILES") == nullptr);
            // Monotone mode inference & pruning: mode 1 = flat HW_pad, mode 2 = IG3 row-aligned H*W_pad
            for (;;) {
                bool changed = false;
                for (size_t tid = 0; tid < nT; ++tid) {
                    if (!mode[tid]) continue;
                    const auto &op = g_ops[(size_t)prod_op[tid]];
                    uint8_t want_mode = 0u;
                    if (ig3_tiles && (op.flags & X1E_NPU_CONV_FLAG_IG3) && is_kxk_tile_nc_producer(op) &&
                        g_tensors[tid].dims[3] >= 15u && g_tensors[tid].dims[3] <= 240u &&
                        (g_tensors[tid].dims[1] & 31u) == 0u) {
                        want_mode = ((g_tensors[tid].dims[3] & 31u) == 0u) ? 1u : 2u;
                    } else if (is_1x1_hmx_conv(op) && op.out == tid &&
                               (g_tensors[tid].dims[2] * g_tensors[tid].dims[3] > 1u)) {
                        want_mode = 1u;
                    } else if (op.opcode == X1E_NPU_GOP_UNARY_ACT && op.in[0] < nT && mode[op.in[0]] &&
                               g_tensors[op.in[0]].byte_size == g_tensors[tid].byte_size) {
                        uint32_t uact = op.act ? op.act : op.p[0];
                        if (is_zero_preserving_act(uact)) want_mode = mode[op.in[0]];
                    } else if (op.opcode == X1E_NPU_GOP_BINARY_EW && op.in[0] < nT && op.in[1] < nT) {
                        uint32_t bin_op = op.p[0], bcast = op.p[1];
                        if (bcast == 0u && mode[op.in[0]] && mode[op.in[0]] == mode[op.in[1]] &&
                            g_tensors[op.in[0]].byte_size == g_tensors[tid].byte_size &&
                            g_tensors[op.in[1]].byte_size == g_tensors[tid].byte_size &&
                            (bin_op == X1E_NPU_BIN_ADD || bin_op == X1E_NPU_BIN_SUB || bin_op == X1E_NPU_BIN_MUL) &&
                            is_zero_preserving_act(op.act)) {
                            want_mode = mode[op.in[0]];
                        } else if (bcast == 2u && bin_op == X1E_NPU_BIN_MUL && op.act == X1E_NPU_ACT_NONE &&
                                   mode[op.in[0]] && g_tensors[op.in[1]].dtype == X1E_NPU_DTYPE_FP16 &&
                                   g_tensors[op.in[0]].byte_size == g_tensors[tid].byte_size &&
                                   op.p[2] == g_tensors[tid].dims[1]) {
                            want_mode = mode[op.in[0]];
                        }
                    }
                    if (!want_mode) { mode[tid] = 0u; changed = true; continue; }
                    if (mode[tid] != want_mode) { mode[tid] = want_mode; changed = true; }

                    bool ok = true;
                    for (int coi : cons_ops[tid]) {
                        const auto &cop = g_ops[(size_t)coi];
                        bool cok = false;
                        if (is_1x1_hmx_conv(cop) && cop.in[0] == tid && (cop.n_inputs < 3u || cop.in[2] != tid)) {
                            /* mode 2 (row-aligned) consumers must unpack back to NCHW (cop.out mode == 0) */
                            cok = (want_mode == 1u) || (cop.out < nT && mode[cop.out] == 0u);
                        } else if (cop.opcode == X1E_NPU_GOP_UNARY_ACT && cop.in[0] == tid && cop.out < nT &&
                                   mode[cop.out] == want_mode) {
                            uint32_t uact = cop.act ? cop.act : cop.p[0];
                            cok = is_zero_preserving_act(uact);
                        } else if (cop.opcode == X1E_NPU_GOP_BINARY_EW && cop.out < nT && mode[cop.out] == want_mode) {
                            uint32_t bin_op = cop.p[0], bcast = cop.p[1];
                            if (bcast == 0u && cop.in[0] < nT && cop.in[1] < nT &&
                                mode[cop.in[0]] == want_mode && mode[cop.in[1]] == want_mode &&
                                g_tensors[cop.in[0]].byte_size == g_tensors[cop.out].byte_size &&
                                g_tensors[cop.in[1]].byte_size == g_tensors[cop.out].byte_size &&
                                (bin_op == X1E_NPU_BIN_ADD || bin_op == X1E_NPU_BIN_SUB || bin_op == X1E_NPU_BIN_MUL) &&
                                is_zero_preserving_act(cop.act)) {
                                cok = true;
                            } else if (bcast == 2u && bin_op == X1E_NPU_BIN_MUL && cop.act == X1E_NPU_ACT_NONE &&
                                       cop.in[0] == tid && cop.in[1] < nT && g_tensors[cop.in[1]].dtype == X1E_NPU_DTYPE_FP16 &&
                                       g_tensors[cop.in[0]].byte_size == g_tensors[cop.out].byte_size &&
                                       cop.p[2] == g_tensors[cop.out].dims[1]) {
                                cok = true;
                            }
                        } else if (cop.opcode == X1E_NPU_GOP_POOL && cop.in[0] == tid &&
                                   cop.p[0] == X1E_NPU_POOL_GLOBAL_AVG && cop.act == X1E_NPU_ACT_NONE &&
                                   cop.p[1] == 1u && !(cop.flags & X1E_NPU_FLAG_NHWC)) {
                            cok = true;
                        } else if (cop.opcode == X1E_NPU_GOP_REDUCE && cop.in[0] == tid &&
                                   (cop.p[0] == X1E_NPU_RED_SUM || cop.p[0] == X1E_NPU_RED_MEAN) &&
                                   (cop.p[3] ? cop.p[3] : 1u) == 1u &&
                                   cop.p[1] == g_tensors[tid].dims[1] &&
                                   cop.p[2] == g_tensors[tid].dims[2] * g_tensors[tid].dims[3]) {
                            cok = true;
                        }
                        if (!cok) { ok = false; break; }
                    }
                    if (!ok) { mode[tid] = 0u; changed = true; }
                }
                if (!changed) break;
            }
            /* Lifetime-reusing pool for expanded TILE_NC allocations (serial RegNetY SE blocks share ~2 buffers) */
            struct TnItem { size_t tid; int birth; int death; uint32_t new_bytes; uint32_t new_aligned; };
            std::vector<TnItem> tn_items;
            for (size_t tid = 0; tid < nT; ++tid) {
                if (!mode[tid]) continue;
                const auto &t = g_tensors[tid];
                const uint32_t C = t.dims[1], H = t.dims[2], W = t.dims[3];
                const uint32_t new_bytes = (mode[tid] == 2u)
                    ? (((C + 31u) >> 5) * H * ((W + 31u) >> 5) * 2048u)
                    : (((C + 31u) >> 5) * ((H * W + 31u) >> 5) * 2048u);
                int d_op = prod_op[tid];
                for (int coi : cons_ops[tid]) { if (coi > d_op) d_op = coi; }
                tn_items.push_back({ tid, prod_op[tid], d_op, new_bytes, (new_bytes + 127u) & ~127u });
            }
            const uint32_t tn_vtcm_limit = std::min<uint32_t>(vtcm_arena_limit, 5632u * 1024u);
            std::sort(tn_items.begin(), tn_items.end(), [](const TnItem &a, const TnItem &b) {
                return a.birth < b.birth;
            });
            std::vector<FreeBlock> tn_vtcm_free, tn_scratch_free;
            struct TnLive { int death; bool in_vtcm; uint32_t off; uint32_t size; };
            std::vector<TnLive> tn_live;
            uint32_t tn_cnt = 0u;
            for (const auto &it : tn_items) {
                for (size_t li = 0; li < tn_live.size();) {
                    if (tn_live[li].death < it.birth) {
                        free_pool_push(tn_live[li].in_vtcm ? tn_vtcm_free : tn_scratch_free, tn_live[li].off, tn_live[li].size);
                        tn_live[li] = tn_live.back();
                        tn_live.pop_back();
                    } else {
                        ++li;
                    }
                }
                auto &t = g_tensors[it.tid];
                const uint32_t old_aligned = (t.byte_size + 127u) & ~127u;
                t.dtype = X1E_NPU_DTYPE_HMX_TILE_NC;
                t.byte_size = it.new_bytes;
                if (it.new_bytes > old_aligned) {
                    uint32_t boff = 0u;
                    bool in_vtcm = false;
                    if (free_pool_pop(tn_vtcm_free, it.new_aligned, boff)) {
                        in_vtcm = true;
                    } else if (vtcm_cursor + it.new_aligned <= tn_vtcm_limit) {
                        in_vtcm = true;
                        boff = vtcm_cursor;
                        vtcm_cursor += it.new_aligned;
                    } else if (free_pool_pop(tn_scratch_free, it.new_aligned, boff)) {
                        in_vtcm = false;
                    } else {
                        in_vtcm = false;
                        boff = ext_scratch_cursor;
                        ext_scratch_cursor += it.new_aligned;
                        if (ext_scratch_cursor > out_proc.total_ext_scratch_bytes)
                            out_proc.total_ext_scratch_bytes = ext_scratch_cursor;
                    }
                    t.loc = in_vtcm ? X1E_NPU_TLOC_VTCM_ARENA : X1E_NPU_TLOC_EXT_BUF;
                    t.ext_idx = in_vtcm ? 0u : 2u;
                    t.byte_offset = boff;
                    tn_live.push_back({ it.death, in_vtcm, boff, it.new_aligned });
                }
                tn_cnt++;
            }
            if (ane_log_enabled() && tn_cnt > 0u) {
                fprintf(stderr, "[x1e-ane] tile-native pass '%s': %u tensors promoted to HMX_TILE_NC\n",
                        out_proc.name.c_str(), tn_cnt);
            }
        }
    }

    if (g_tensors.size() > 1024u || g_ops.size() > 1024u) {
        fail_reason = "graph exceeds 1024 tensor/op limit";
        return false;
    }

#if defined(X1E_ANE_TRACE_TENSORS)
    out_proc.trace_tensors = std::move(tid_map);
#endif
    /* Serialize EXEC_GRAPH plan header + tensors + ops */
    x1e_npu_graph_hdr_t hdr = {};
    hdr.magic = X1E_NPU_GRAPH_MAGIC;
    hdr.version = 1u;
    hdr.n_tensors = (uint16_t)g_tensors.size();
    hdr.n_ops = (uint16_t)g_ops.size();
    hdr.arena_bytes = (vtcm_cursor > 0u) ? ((vtcm_cursor + 4095u) & ~4095u) : 4096u;
    size_t plen = sizeof(hdr) + g_tensors.size() * sizeof(x1e_npu_graph_tensor_t) + g_ops.size() * sizeof(x1e_npu_graph_op_t);
    out_proc.exec_plan.resize(plen);
    memcpy(out_proc.exec_plan.data(), &hdr, sizeof(hdr));
    memcpy(out_proc.exec_plan.data() + sizeof(hdr), g_tensors.data(), g_tensors.size() * sizeof(x1e_npu_graph_tensor_t));
    memcpy(out_proc.exec_plan.data() + sizeof(hdr) + g_tensors.size() * sizeof(x1e_npu_graph_tensor_t),
           g_ops.data(), g_ops.size() * sizeof(x1e_npu_graph_op_t));

    if (ane_log_enabled()) {
        fprintf(stderr, "[x1e-ane] compiled proc '%s': ops=%u tensors=%u arena=%uKB wt=%zuB prepacks=%zu\n",
                out_proc.name.c_str(), hdr.n_ops, hdr.n_tensors, hdr.arena_bytes / 1024u,
                wt_dedup.wt_buf.size(), wt_dedup.prepacks.size());
    }
    return true;
}

static std::shared_ptr<CompiledModelPlan> compile_mil_from_url_impl(NSURL *url) {
    auto plan = std::make_shared<CompiledModelPlan>();
    plan->checked = true;
    if (!url || !url.path) { plan->fail_reason = "nil modelURL"; return plan; }

    NSString *p = url.path;
    NSString *base = p;
    /* aned persists a model as the *directory* "<cid>.mil/" (model.mil + weights); only strip
     * the last component when the path really is a .mil file. */
    BOOL pIsDir = NO;
    const BOOL pExists = [[NSFileManager defaultManager] fileExistsAtPath:p isDirectory:&pIsDir];
    if ([p hasSuffix:@".mil"] && !(pExists && pIsDir)) base = [p stringByDeletingLastPathComponent];
    plan->base_path = base ? [base UTF8String] : "";

    NSArray<NSString *> *milCandidates = @[
        p,
        [base stringByAppendingPathComponent:@"model.mil"],
        [base stringByAppendingPathComponent:@"main.mil"],
        [base stringByAppendingPathComponent:@"model.espresso.net"]
    ];
    NSString *milText = nil;
    for (NSString *cand in milCandidates) {
        BOOL isDir = NO;
        if ([[NSFileManager defaultManager] fileExistsAtPath:cand isDirectory:&isDir] && !isDir) {
            if ([cand hasSuffix:@".mil"]) {
                milText = [NSString stringWithContentsOfFile:cand encoding:NSUTF8StringEncoding error:nil];
                if (milText) break;
            }
        }
    }
    if (!milText) { plan->fail_reason = "no .mil file found"; return plan; }

    std::string raw = [milText UTF8String];
    /* Strip // line comments */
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
    if (funcs.empty()) { plan->fail_reason = "no func main"; return plan; }

    const std::string url_cstr = [p UTF8String] ? [p UTF8String] : "";
    const bool is_e5_ane_mil = (url_cstr.find("ane_mil_model") != std::string::npos) ||
                               (clean.find("func main_ane") != std::string::npos);

    struct CompileJob {
        size_t func_idx = 0;
        std::string name;
        std::vector<std::string> aliases;
        ShapeDict flex_map;
    };
    std::vector<CompileJob> jobs;

    if (funcs.size() > 1u) {
        for (size_t fi = 0; fi < funcs.size(); ++fi) {
            ShapeDict def_sh;
            std::vector<std::pair<std::string, ShapeDict>> enum_sh;
            parse_flexible_shapes(funcs[fi].func_attrs, def_sh, enum_sh);
            CompileJob jb;
            jb.func_idx = fi;
            jb.name = funcs[fi].name;
            if (fi == 0u && jb.name != "main" && jb.name != "main_ane") {
                jb.aliases = {"main", "main_ane"};
            }
            jb.flex_map = std::move(def_sh);
            jobs.push_back(std::move(jb));
        }
    } else {
        ShapeDict def_sh;
        std::vector<std::pair<std::string, ShapeDict>> enum_sh;
        parse_flexible_shapes(funcs[0].func_attrs, def_sh, enum_sh);
        if (enum_sh.size() > 1u) {
            for (size_t ei = 0; ei < enum_sh.size(); ++ei) {
                CompileJob jb;
                jb.func_idx = 0u;
                jb.name = "main_ane_" + enum_sh[ei].first;
                jb.aliases = {"main_" + enum_sh[ei].first, enum_sh[ei].first};
                if (enum_sh[ei].second == def_sh || (def_sh.empty() && ei == 0u)) {
                    jb.aliases.push_back("main");
                    jb.aliases.push_back("main_ane");
                }
                jb.flex_map = enum_sh[ei].second;
                jobs.push_back(std::move(jb));
            }
        } else {
            CompileJob jb;
            jb.func_idx = 0u;
            jb.name = funcs[0].name;
            /* Check explicit /main_<key>/ (excluding /main_ane) if present */
            std::string shape_key;
            size_t search_pos = 0u;
            while (true) {
                size_t mk = url_cstr.find("/main_", search_pos);
                if (mk == std::string::npos) break;
                size_t ks = mk + 6u;
                size_t ke = url_cstr.find('/', ks);
                if (ke == std::string::npos) ke = url_cstr.size();
                if (ke > ks) {
                    std::string cand = url_cstr.substr(ks, ke - ks);
                    if (cand != "ane") shape_key = cand;
                }
                search_pos = ks;
            }
            if (!shape_key.empty() && !enum_sh.empty()) {
                for (const auto &kv : enum_sh) {
                    if (kv.first == shape_key) { jb.flex_map = kv.second; break; }
                }
            }
            if (jb.flex_map.empty()) jb.flex_map = std::move(def_sh);
            if (jb.flex_map.empty() && !enum_sh.empty()) jb.flex_map = enum_sh[0].second;
            jobs.push_back(std::move(jb));
        }
    }

    if (ane_log_enabled()) {
        fprintf(stderr, "[x1e-ane] parsed %zu MIL func(s), building %zu proc(s) for %s\n",
                funcs.size(), jobs.size(), url_cstr.c_str());
    }

    WtDedupState wt_dedup{ plan->host_wt_init, plan->prepacks };
    const bool multi_proc = (jobs.size() > 1u);
    for (const auto &jb : jobs) {
        SubProc sp;
        sp.name = jb.name;
        sp.aliases = jb.aliases;
        std::string err;
        if (!compile_mil_func_to_proc(funcs[jb.func_idx], jb.flex_map, plan->base_path,
                                      is_e5_ane_mil, wt_dedup, sp, err)) {
            plan->fail_reason = err;
            return plan;
        }
        if (multi_proc) {
            plan->procs.push_back(std::move(sp));
        } else {
            plan->proc_name = std::move(sp.name);
            plan->inputs = std::move(sp.inputs);
            plan->outputs = std::move(sp.outputs);
            plan->total_in_bytes = sp.total_in_bytes;
            plan->total_out_bytes = sp.total_out_bytes;
            plan->total_ext_scratch_bytes = sp.total_ext_scratch_bytes;
            plan->exec_plan = std::move(sp.exec_plan);
        }
    }

    plan->total_wt_bytes = (uint32_t)std::max<size_t>(4096u, plan->host_wt_init.size());
    plan->supported = true;
    if (ane_log_enabled()) {
        fprintf(stderr, "[x1e-ane] compile OK: procs=%zu wt=%uB prepacks=%zu\n",
                multi_proc ? plan->procs.size() : 1u, plan->total_wt_bytes, plan->prepacks.size());
    }
    return plan;
}

static std::shared_ptr<CompiledModelPlan> compile_mil_from_url(NSURL *url) {
    auto plan = compile_mil_from_url_impl(url);
    if (plan->supported) {
        record_bridge_stats(1u, 0u, nullptr, 0u, 0u, 0u);
    } else {
        record_bridge_stats(0u, 1u, plan->fail_reason.c_str(), 0u, 0u, 0u);
    }
    return plan;
}

static bool prepare_plan_on_dsp(std::shared_ptr<CompiledModelPlan> &plan) {
    if (!plan || !plan->supported) return false;
    const bool multi = !plan->procs.empty();
    if (plan->exec_plan.empty() && !multi) return false;
    auto &st = g_state();
    std::lock_guard<std::mutex> lk(st.mu);
    if (plan->npu_ready) return true;
    if (!st.ensure_dsp()) return false;

    /* Multi-proc (EnumeratedShapes) plans: weights + prepacks are shared; each SubProc gets its
     * exec plan / scratch / staging buffers lazily on first use (ensure_subproc_on_dsp_locked). */
    uint32_t pl_sz = std::max<uint32_t>(4096u, (uint32_t)plan->exec_plan.size());
    uint32_t wt_sz = std::max<uint32_t>(4096u, plan->total_wt_bytes);
    uint32_t sc_sz = std::max<uint32_t>(4096u, plan->total_ext_scratch_bytes);

    if ((!multi && (st.rpc.alloc_flags ? st.rpc.alloc_flags(st.sess, pl_sz, X1E_NPU_MEM_STATIC_RO, &plan->buf_plan)
                                       : st.rpc.alloc(st.sess, pl_sz, 0u, &plan->buf_plan)) != 0) ||
        (st.rpc.alloc_flags ? st.rpc.alloc_flags(st.sess, wt_sz, X1E_NPU_MEM_STATIC_RO, &plan->buf_wt)
                            : st.rpc.alloc(st.sess, wt_sz, 0u, &plan->buf_wt)) != 0 ||
        (!multi && (st.rpc.alloc_flags ? st.rpc.alloc_flags(st.sess, sc_sz, X1E_NPU_MEM_DSP_ONLY, &plan->buf_scratch)
                                       : st.rpc.alloc(st.sess, sc_sz, 0u, &plan->buf_scratch)) != 0)) {
        st.rpc.free_buf(st.sess, &plan->buf_plan);
        st.rpc.free_buf(st.sess, &plan->buf_wt);
        st.rpc.free_buf(st.sess, &plan->buf_scratch);
        return false;
    }

    if (!multi) {
        memset(plan->buf_plan.cpu_ptr, 0, pl_sz);
        memcpy(plan->buf_plan.cpu_ptr, plan->exec_plan.data(), plan->exec_plan.size());
    }

    memset(plan->buf_wt.cpu_ptr, 0, wt_sz);
    if (!plan->host_wt_init.empty()) {
        memcpy(plan->buf_wt.cpu_ptr, plan->host_wt_init.data(), plan->host_wt_init.size());
    }
    plan->buf_ins.assign(plan->inputs.size(), x1e_npu_buf_t{});
    plan->buf_outs.assign(plan->outputs.size(), x1e_npu_buf_t{});

    /* Run loadModel PREPACK_HMX_F16 passes on DSP into packed_off inside buf_wt */
    for (const auto &pj : plan->prepacks) {
        uint32_t pk_bytes = (((pj.N + 31u) >> 5) * ((pj.K + 31u) >> 5)) * 2048u;
        x1e_npu_buf_t bTmpRaw = {}, bTmpPk = {};
        if (st.rpc.alloc(st.sess, (size_t)pj.N * pj.K * 2u, 0u, &bTmpRaw) != 0 ||
            st.rpc.alloc(st.sess, pk_bytes, 0u, &bTmpPk) != 0) {
            st.rpc.free_buf(st.sess, &bTmpRaw);
            st.rpc.free_buf(st.sess, &bTmpPk);
            plan->npu_ready = true;
            st.release_plan_bufs(*plan);
            return false;
        }
        memcpy(bTmpRaw.cpu_ptr, (uint8_t *)plan->buf_wt.cpu_ptr + pj.raw_off, (size_t)pj.N * pj.K * 2u);
        uint32_t prm[4] = { pj.N, pj.K, pj.transB, 0u };
        x1e_npu_arg_t args[3] = {
            { prm, sizeof(prm), 0u, 0u },
            { nullptr, (size_t)pj.N * pj.K * 2u, bTmpRaw.buf_id, 0u },
            { nullptr, pk_bytes, bTmpPk.buf_id, 0u }
        };
        int rc = st.rpc.invoke(st.sess, st.skel_mod,
                               X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16, 2u, 1u),
                               args, 15000u);
        if (rc == 0) {
            memcpy((uint8_t *)plan->buf_wt.cpu_ptr + pj.packed_off, bTmpPk.cpu_ptr, pk_bytes);
        }
        st.rpc.free_buf(st.sess, &bTmpRaw);
        st.rpc.free_buf(st.sess, &bTmpPk);
        if (rc != 0) {
            plan->npu_ready = true;
            st.release_plan_bufs(*plan);
            return false;
        }
    }

    plan->npu_ready = true;
    return true;
}

/* Lazily give one SubProc of a multi-proc plan its own exec plan + scratch on the DSP (caller holds st.mu;
 * parent plan must already be prepared so buf_wt holds the shared weights). */
static bool ensure_subproc_on_dsp_locked(BridgeState &st, SubProc &sp) {
    if (sp.dsp_ready) return true;
    if (sp.exec_plan.empty()) return false;
    uint32_t pl_sz = std::max<uint32_t>(4096u, (uint32_t)sp.exec_plan.size());
    uint32_t sc_sz = std::max<uint32_t>(4096u, sp.total_ext_scratch_bytes);
    if ((st.rpc.alloc_flags ? st.rpc.alloc_flags(st.sess, pl_sz, X1E_NPU_MEM_STATIC_RO, &sp.buf_plan)
                            : st.rpc.alloc(st.sess, pl_sz, 0u, &sp.buf_plan)) != 0 ||
        (st.rpc.alloc_flags ? st.rpc.alloc_flags(st.sess, sc_sz, X1E_NPU_MEM_DSP_ONLY, &sp.buf_scratch)
                            : st.rpc.alloc(st.sess, sc_sz, 0u, &sp.buf_scratch)) != 0) {
        st.rpc.free_buf(st.sess, &sp.buf_plan);
        st.rpc.free_buf(st.sess, &sp.buf_scratch);
        return false;
    }
    memset(sp.buf_plan.cpu_ptr, 0, pl_sz);
    memcpy(sp.buf_plan.cpu_ptr, sp.exec_plan.data(), sp.exec_plan.size());
    sp.buf_ins.assign(sp.inputs.size(), x1e_npu_buf_t{});
    sp.buf_outs.assign(sp.outputs.size(), x1e_npu_buf_t{});
    sp.dsp_ready = true;
    return true;
}

static inline bool core_use_bpr64(uint32_t W, uint32_t rows, size_t cap_bytes, uint32_t &out_bpr64) {
    out_bpr64 = ((W * 2u) + 63u) & ~63u;
    if (rows > 1u && W > 0u && ((W * 2u) % 64u) != 0u) {
        const size_t raw64 = static_cast<size_t>(out_bpr64) * rows;
        if (cap_bytes >= raw64) return true;
    }
    return false;
}

static uint64_t iosurface_copy_to_f16(IOSurfaceRef srf, uint16_t *dst_f16, uint32_t elms,
                                      uint32_t logical_w = 0u, uint32_t logical_rows = 0u) {
    IOSurfaceLock(srf, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(srf);
    size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    OSType fmt = IOSurfaceGetPixelFormat(srf);
    size_t bpe = IOSurfaceGetBytesPerElement(srf);
    size_t w = IOSurfaceGetWidth(srf);
    size_t h = IOSurfaceGetHeight(srf);
    size_t bpr = IOSurfaceGetBytesPerRow(srf);
    bool is_f32 = (fmt == 0x4C303066u /* 'L00f' */) || (fmt == 0 && bpe == 4u);
    size_t esz = is_f32 ? 4u : 2u;
    uint64_t copied = 0u;
    uint32_t bpr64 = 0u;

    if (base && w > 0 && h > 1 && bpr >= w * esz && w * h >= elms && (h - 1u) * bpr + w * esz <= alloc_sz) {
        size_t done = 0;
        for (size_t r = 0; r < h && done < elms; ++r) {
            const uint8_t *row = base + r * bpr;
            size_t cnt = std::min<size_t>(w, elms - done);
            if (is_f32) {
                const float *f = (const float *)row;
                for (size_t c = 0; c < cnt; ++c) dst_f16[done + c] = f32_to_f16_bits(f[c]);
                copied += (uint64_t)cnt * 4u;
            } else {
                memcpy(dst_f16 + done, row, cnt * 2u);
                copied += (uint64_t)cnt * 2u;
            }
            done += cnt;
        }
    } else if (base && !is_f32 && core_use_bpr64(logical_w, logical_rows, alloc_sz, bpr64)) {
        for (uint32_t r = 0u; r < logical_rows; ++r) {
            if ((size_t)r * bpr64 + (size_t)logical_w * 2u > alloc_sz) break;
            memcpy(dst_f16 + (size_t)r * logical_w, base + (size_t)r * bpr64, (size_t)logical_w * 2u);
            copied += (uint64_t)logical_w * 2u;
        }
    } else if (base) {
        if (is_f32 && alloc_sz >= (size_t)elms * 4u) {
            const float *f = (const float *)base;
            for (uint32_t i = 0; i < elms; ++i) dst_f16[i] = f32_to_f16_bits(f[i]);
            copied = (uint64_t)elms * 4u;
        } else {
            size_t cpy = std::min<size_t>(alloc_sz, (size_t)elms * 2u);
            memcpy(dst_f16, base, cpy);
            copied = (uint64_t)cpy;
        }
    }
    IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
    return copied;
}

static uint64_t iosurface_copy_from_f16(IOSurfaceRef srf, const uint16_t *src_f16, uint32_t elms,
                                        uint32_t logical_w = 0u, uint32_t logical_rows = 0u) {
    IOSurfaceLock(srf, 0, nullptr);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(srf);
    size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    OSType fmt = IOSurfaceGetPixelFormat(srf);
    size_t bpe = IOSurfaceGetBytesPerElement(srf);
    size_t w = IOSurfaceGetWidth(srf);
    size_t h = IOSurfaceGetHeight(srf);
    size_t bpr = IOSurfaceGetBytesPerRow(srf);
    bool is_f32 = (fmt == 0x4C303066u) || (fmt == 0 && bpe == 4u);
    size_t esz = is_f32 ? 4u : 2u;
    uint64_t copied = 0u;
    uint32_t bpr64 = 0u;

    if (base && w > 0 && h > 1 && bpr >= w * esz && w * h >= elms && (h - 1u) * bpr + w * esz <= alloc_sz) {
        size_t done = 0;
        for (size_t r = 0; r < h && done < elms; ++r) {
            uint8_t *row = base + r * bpr;
            size_t cnt = std::min<size_t>(w, elms - done);
            if (is_f32) {
                float *f = (float *)row;
                for (size_t c = 0; c < cnt; ++c) f[c] = f16_bits_to_f32(src_f16[done + c]);
                copied += (uint64_t)cnt * 4u;
            } else {
                memcpy(row, src_f16 + done, cnt * 2u);
                copied += (uint64_t)cnt * 2u;
            }
            done += cnt;
        }
    } else if (base && !is_f32 && core_use_bpr64(logical_w, logical_rows, alloc_sz, bpr64)) {
        for (uint32_t r = 0u; r < logical_rows; ++r) {
            if ((size_t)r * bpr64 + (size_t)logical_w * 2u > alloc_sz) break;
            memcpy(base + (size_t)r * bpr64, src_f16 + (size_t)r * logical_w, (size_t)logical_w * 2u);
            if (bpr64 > logical_w * 2u && (size_t)(r + 1u) * bpr64 <= alloc_sz) {
                memset(base + (size_t)r * bpr64 + (size_t)logical_w * 2u, 0, bpr64 - (size_t)logical_w * 2u);
            }
            copied += (uint64_t)logical_w * 2u;
        }
    } else if (base) {
        if (is_f32 && alloc_sz >= (size_t)elms * 4u) {
            float *f = (float *)base;
            for (uint32_t i = 0; i < elms; ++i) f[i] = f16_bits_to_f32(src_f16[i]);
            copied = (uint64_t)elms * 4u;
        } else {
            size_t cpy = std::min<size_t>(alloc_sz, (size_t)elms * 2u);
            memcpy(base, src_f16, cpy);
            copied = (uint64_t)cpy;
        }
    }
    IOSurfaceUnlock(srf, 0, nullptr);
    return copied;
}

static uint64_t iosurface_copy_to_bgra8(IOSurfaceRef srf, uint8_t *dst_bgra, uint32_t H, uint32_t W) {
    IOSurfaceLock(srf, kIOSurfaceLockReadOnly, nullptr);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(srf);
    size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    size_t bpr = IOSurfaceGetBytesPerRow(srf);
    uint64_t copied = 0u;
    if (base && H > 0u && W > 0u) {
        size_t row_bytes = (size_t)W * 4u;
        size_t eff_bpr = (bpr >= row_bytes) ? bpr : row_bytes;
        for (uint32_t r = 0u; r < H; ++r) {
            size_t src_off = (size_t)r * eff_bpr;
            if (src_off + row_bytes <= alloc_sz) {
                memcpy(dst_bgra + (size_t)r * row_bytes, base + src_off, row_bytes);
                copied += row_bytes;
            }
        }
    }
    IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
    return copied;
}

static bool can_zero_copy_surface_desc(IOSurfaceRef srf, const RuntimeTensorDesc &td) {
    if (!srf || td.byte_off != 0u || td.elms == 0u || !td.layout.plain()) return false;
    OSType fmt = IOSurfaceGetPixelFormat(srf);
    size_t bpe = IOSurfaceGetBytesPerElement(srf);
    size_t w = IOSurfaceGetWidth(srf);
    size_t h = IOSurfaceGetHeight(srf);
    size_t bpr = IOSurfaceGetBytesPerRow(srf);
    size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    if (td.dtype == "pixel_buffer_bgra8") {
        uint32_t H = (td.shape.size() >= 2) ? td.shape[0] : (uint32_t)h;
        uint32_t W = (td.shape.size() >= 2) ? td.shape[1] : (uint32_t)w;
        if (H == 0u || W == 0u || alloc_sz < (size_t)H * W * 4u) return false;
        return (bpr == (size_t)W * 4u) || (alloc_sz == (size_t)H * bpr && (bpr % 4u) == 0u);
    }
    if ((fmt == 0x4C303066u /* 'L00f' */) || (fmt == 0 && bpe == 4u)) return false;
    if (alloc_sz < (size_t)td.elms * 2u) return false;
    if (h > 1 && w > 0 && bpr != w * 2u) return false;
    const bool packed_2d = (h > 1 && w > 0 && bpr == w * 2u && w * h >= td.elms);
    if (!packed_2d && !td.dsp_handles_bpr64 && td.shape.size() >= 2u && td.shape.back() > 0u) {
        uint32_t lw = td.shape.back();
        uint32_t lrows = td.elms / lw;
        uint32_t bpr64 = 0u;
        if (core_use_bpr64(lw, lrows, alloc_sz, bpr64)) return false;
    }
    return true;
}

static bool dsp_query_iosurface_size(uint32_t sid, size_t &out_aligned_bytes);
static bool dsp_read_iosurface_bytes(uint32_t sid, std::vector<uint8_t> &out_bytes);
static bool dsp_write_iosurface_bytes(uint32_t sid, const uint8_t *data, size_t len, size_t *out_cap);

// Only populated by cross-process writers during a dual probe. Allocation size
// alone cannot distinguish compact and padded rows in the same 4 KiB page.
struct RawOutputLayout {
    size_t width = 0;
    size_t rows = 0;
    size_t bytes = 0;
};

static bool exec_plan_on_surfaces(std::shared_ptr<CompiledModelPlan> &plan, int proc_idx,
                                  const IOSurfaceRef *in_srfs, const uint32_t *in_sids, size_t n_in,
                                  const IOSurfaceRef *out_srfs, const uint32_t *out_sids, size_t n_out,
                                  uint64_t *out_copy_bytes,
                                  const char **err_msg, RawOutputLayout *raw_layouts = nullptr) {
    if (out_copy_bytes) *out_copy_bytes = 0u;
    if (err_msg) *err_msg = nullptr;
    if (!plan || !plan->supported || !prepare_plan_on_dsp(plan)) {
        if (err_msg) *err_msg = plan ? plan->fail_reason.c_str() : "invalid plan";
        return false;
    }
    /* Select the procedure view: the plan itself, or one SubProc of a multi-proc plan. */
    SubProc *spv = nullptr;
    if (!plan->procs.empty()) {
        if (proc_idx < 0 || (size_t)proc_idx >= plan->procs.size()) {
            if (err_msg) *err_msg = "invalid NPU procedure index";
            return false;
        }
        spv = &plan->procs[(size_t)proc_idx];
        std::lock_guard<std::mutex> lk(g_state().mu);
        if (!ensure_subproc_on_dsp_locked(g_state(), *spv)) {
            if (err_msg) *err_msg = "alloc NPU procedure buffers failed";
            return false;
        }
    }
    const std::vector<RuntimeTensorDesc> &v_inputs = spv ? spv->inputs : plan->inputs;
    const std::vector<RuntimeTensorDesc> &v_outputs = spv ? spv->outputs : plan->outputs;
    std::vector<x1e_npu_buf_t> &v_buf_ins = spv ? spv->buf_ins : plan->buf_ins;
    std::vector<x1e_npu_buf_t> &v_buf_outs = spv ? spv->buf_outs : plan->buf_outs;
    const size_t v_plan_len = spv ? spv->exec_plan.size() : plan->exec_plan.size();
    const x1e_npu_buf_t &v_buf_plan = spv ? spv->buf_plan : plan->buf_plan;
    const x1e_npu_buf_t &v_buf_scratch = spv ? spv->buf_scratch : plan->buf_scratch;
    if (n_in != v_inputs.size() || n_out != v_outputs.size()) {
        if (err_msg) *err_msg = "IO surface count mismatch";
        return false;
    }
    const bool packed_out = graph_packs_outputs(n_in, n_out);
    const size_t n_out_args = packed_out ? 1u : n_out;
    if (!packed_out && !graph_io_fits(n_in, n_out)) {
        if (err_msg) *err_msg = "EXEC_GRAPH exceeds 16 arguments";
        return false;
    }

    std::vector<IOSurfaceRef> eff_in_srf(n_in, nullptr), eff_out_srf(n_out, nullptr);
    std::vector<IOSurfaceRef> owned_srfs;
    for (size_t i = 0; i < n_in; ++i) {
        eff_in_srf[i] = in_srfs ? in_srfs[i] : ((in_sids && in_sids[i]) ? IOSurfaceLookup(in_sids[i]) : nullptr);
        if (!in_srfs && eff_in_srf[i]) owned_srfs.push_back(eff_in_srf[i]);
    }
    for (size_t j = 0; j < n_out; ++j) {
        eff_out_srf[j] = out_srfs ? out_srfs[j] : ((out_sids && out_sids[j]) ? IOSurfaceLookup(out_sids[j]) : nullptr);
        if (!out_srfs && eff_out_srf[j]) owned_srfs.push_back(eff_out_srf[j]);
    }

    uint64_t copy_bytes = 0u;
    std::vector<x1e_npu_buf_t> zc_ins(n_in), zc_outs(n_out);
    std::vector<uint8_t> zc_in_ok(n_in, 0u), zc_out_ok(n_out, 0u);
    std::vector<IOSurfaceRef> locked_ins(n_in, nullptr), locked_outs(n_out, nullptr);
    auto &st = g_state();

    auto release_io_unlocked = [&](bool rel_in, bool rel_out) {
        if (rel_in) {
            for (size_t i = 0; i < n_in; ++i) {
                if (zc_in_ok[i]) { st.rpc.free_buf(st.sess, &zc_ins[i]); zc_in_ok[i] = 0u; }
                if (locked_ins[i]) { IOSurfaceUnlock(locked_ins[i], kIOSurfaceLockReadOnly, nullptr); locked_ins[i] = nullptr; }
            }
        }
        if (rel_out) {
            for (size_t j = 0; j < n_out; ++j) {
                if (zc_out_ok[j]) { st.rpc.free_buf(st.sess, &zc_outs[j]); zc_out_ok[j] = 0u; }
                if (locked_outs[j]) { IOSurfaceUnlock(locked_outs[j], 0, nullptr); locked_outs[j] = nullptr; }
            }
        }
    };
    auto release_owned = [&]() {
        for (IOSurfaceRef s : owned_srfs) CFRelease(s);
        owned_srfs.clear();
    };

    auto try_import_slot = [&](IOSurfaceRef srf, uint32_t sid, const RuntimeTensorDesc &td,
                               bool readonly, x1e_npu_buf_t &zc_buf, uint8_t &zc_ok,
                               IOSurfaceRef &locked_srf) {
        if (st.rpc.import_iosurf == nullptr || sid == 0u) return;
        if (srf) {
            if (!can_zero_copy_surface_desc(srf, td)) return;
            uint32_t lopt = readonly ? kIOSurfaceLockReadOnly : 0u;
            IOSurfaceLock(srf, lopt, nullptr);
            if (st.rpc.import_iosurf(st.sess, sid, IOSurfaceGetAllocSize(srf), &zc_buf) == 0 && zc_buf.buf_id != 0u) {
                zc_ok = 1u;
                locked_srf = srf;
            } else {
                memset(&zc_buf, 0, sizeof(zc_buf));
                IOSurfaceUnlock(srf, lopt, nullptr);
            }
        } else if (td.byte_off == 0u && td.layout.plain()) {
            if (st.rpc.import_iosurf(st.sess, sid, 0u, &zc_buf) == 0 && zc_buf.buf_id != 0u) {
                bool needs_bpr64 = false;
                if (!td.dsp_handles_bpr64 && td.dtype != "pixel_buffer_bgra8" &&
                    td.shape.size() >= 2u && td.shape.back() > 0u) {
                    uint32_t lw = td.shape.back();
                    uint32_t lrows = td.elms / lw;
                    uint32_t bpr64 = 0u;
                    needs_bpr64 = core_use_bpr64(lw, lrows, (size_t)zc_buf.aligned_size, bpr64);
                }
                if (needs_bpr64) {
                    st.rpc.free_buf(st.sess, &zc_buf);
                    memset(&zc_buf, 0, sizeof(zc_buf));
                } else {
                    zc_ok = 1u;
                }
            } else {
                memset(&zc_buf, 0, sizeof(zc_buf));
            }
        }
    };

    auto logical_w_rows = [](const RuntimeTensorDesc &td, uint32_t &lw, uint32_t &lrows) {
        lw = (td.shape.size() >= 2u) ? td.shape.back() : 0u;
        lrows = (lw > 0u) ? (td.elms / lw) : 0u;
    };

    /* How the DSP laid out an output it wrote straight into the client's surface. */
    auto dsp_written_layout = [&](size_t j) -> RawOutputLayout {
        uint32_t lw = 0u, rows = 0u, bpr64 = 0u;
        logical_w_rows(v_outputs[j], lw, rows);
        size_t bytes = size_t(v_outputs[j].elms) * 2u, cap = 0u;
        if (v_outputs[j].dsp_handles_bpr64 && out_sids && out_sids[j] &&
            dsp_query_iosurface_size(out_sids[j], cap) && core_use_bpr64(lw, rows, cap, bpr64)) {
            bytes = size_t(rows) * bpr64;
        }
        return {lw, rows, bytes};
    };

    /* Fast path: single-IPC batch_exec when all IO slots are zero-copy eligible */
    {
        const char *nb_env = getenv("X1E_ANE_NO_BATCH_EXEC");
        bool allow_batch = !(nb_env && nb_env[0] == '1' && nb_env[1] == '\0');
        if (allow_batch && !packed_out && st.rpc.batch_exec != nullptr && (n_in + n_out > 0u)) {
            x1e_npu_batch_surf_t bsurfs[16] = {};
            uint32_t n_bsurfs = 0u;
            bool batch_eligible = true;

            auto add_batch_slot = [&](IOSurfaceRef srf, uint32_t sid, const RuntimeTensorDesc &td, uint32_t arg_idx) -> bool {
                if (sid == 0u) return false;
                if (srf) {
                    if (!can_zero_copy_surface_desc(srf, td)) return false;
                    bsurfs[n_bsurfs++] = { sid, arg_idx, IOSurfaceGetAllocSize(srf), 0ULL };
                    return true;
                }
                if (td.byte_off != 0u || !td.layout.plain()) return false;
                uint64_t reject_ge = 0ULL;
                if (!td.dsp_handles_bpr64 && td.dtype != "pixel_buffer_bgra8" &&
                    td.shape.size() >= 2u && td.shape.back() > 0u) {
                    uint32_t lw = td.shape.back();
                    uint32_t lrows = td.elms / lw;
                    if (lrows > 1u && ((lw * 2u) % 64u) != 0u) {
                        uint32_t bpr64 = ((lw * 2u) + 63u) & ~63u;
                        reject_ge = ((uint64_t)bpr64 * lrows + 4095ULL) & ~4095ULL;
                    }
                }
                bsurfs[n_bsurfs++] = { sid, arg_idx, 0u, reject_ge };
                return true;
            };

            for (size_t i = 0; i < n_in && batch_eligible; ++i) {
                uint32_t sid = eff_in_srf[i] ? IOSurfaceGetID(eff_in_srf[i]) : (in_sids ? in_sids[i] : 0u);
                if (!add_batch_slot(eff_in_srf[i], sid, v_inputs[i], (uint32_t)(3u + i)))
                    batch_eligible = false;
            }
            for (size_t j = 0; j < n_out && batch_eligible; ++j) {
                uint32_t sid = eff_out_srf[j] ? IOSurfaceGetID(eff_out_srf[j]) : (out_sids ? out_sids[j] : 0u);
                if (!add_batch_slot(eff_out_srf[j], sid, v_outputs[j], (uint32_t)(3u + n_in + j)))
                    batch_eligible = false;
            }

            if (batch_eligible) {
                for (size_t i = 0; i < n_in; ++i) {
                    if (eff_in_srf[i]) IOSurfaceLock(eff_in_srf[i], kIOSurfaceLockReadOnly, nullptr);
                }
                for (size_t j = 0; j < n_out; ++j) {
                    if (eff_out_srf[j]) IOSurfaceLock(eff_out_srf[j], 0, nullptr);
                }

                int brc = -1;
                int dsp_ret = -1;
                {
                    std::lock_guard<std::mutex> lk(st.mu);
                    x1e_npu_arg_t args[kGraphArgumentCount] = {};
                    args[0] = { nullptr, v_plan_len, v_buf_plan.buf_id, 0u };
                    args[1] = { nullptr, plan->buf_wt.size, plan->buf_wt.buf_id, 0u };
                    args[2] = { nullptr, v_buf_scratch.size, v_buf_scratch.buf_id, 0u };
                    brc = st.rpc.batch_exec(
                        st.sess, st.skel_mod,
                        X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, (uint32_t)(3u + n_in), (uint32_t)n_out),
                        args, bsurfs, n_bsurfs, 15000u, &dsp_ret);
                }

                for (size_t j = 0; j < n_out; ++j) {
                    if (eff_out_srf[j]) IOSurfaceUnlock(eff_out_srf[j], 0, nullptr);
                }
                for (size_t i = 0; i < n_in; ++i) {
                    if (eff_in_srf[i]) IOSurfaceUnlock(eff_in_srf[i], kIOSurfaceLockReadOnly, nullptr);
                }

                if (brc == 0) {
                    if (dsp_ret != 0) {
                        release_owned();
                        record_bridge_stats(0u, 0u, nullptr, 0u, 1u, 0u);
                        if (out_copy_bytes) *out_copy_bytes = 0u;
                        if (err_msg) *err_msg = "CDSP EXEC_GRAPH execution error";
                        return false;
                    }
                    for (size_t j = 0; j < n_out; ++j) {
                        if (raw_layouts && !eff_out_srf[j]) raw_layouts[j] = dsp_written_layout(j);
                    }
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 1u, 0u, 0u);
                    if (out_copy_bytes) *out_copy_bytes = 0u;
                    return true;
                }
            }
        }
    }

    /* Import zero-copy IOSurfaces wherever possible; fallback per-slot to lazy host staging buffers */
    {
        std::lock_guard<std::mutex> lk(st.mu);
        for (size_t i = 0; i < n_in; ++i) {
            IOSurfaceRef srf = eff_in_srf[i];
            uint32_t sid = srf ? IOSurfaceGetID(srf) : (in_sids ? in_sids[i] : 0u);
            try_import_slot(srf, sid, v_inputs[i], true, zc_ins[i], zc_in_ok[i], locked_ins[i]);
            if (!zc_in_ok[i]) {
                if (!srf && !(in_sids && in_sids[i])) {
                    release_io_unlocked(true, true);
                    release_owned();
                    if (err_msg) *err_msg = "cross-process multi-input IOSurfaceLookup unavailable";
                    return false;
                }
                if (v_buf_ins[i].buf_id == 0u) {
                    uint32_t bsz = std::max<uint32_t>(4096u, v_inputs[i].byte_size);
                    if (st.rpc.alloc(st.sess, bsz, 0u, &v_buf_ins[i]) != 0) {
                        release_io_unlocked(true, true);
                        release_owned();
                        if (err_msg) *err_msg = "alloc staging input buf failed";
                        return false;
                    }
                }
            }
        }
        for (size_t j = 0; j < n_out; ++j) {
            IOSurfaceRef srf = eff_out_srf[j];
            uint32_t sid = srf ? IOSurfaceGetID(srf) : (out_sids ? out_sids[j] : 0u);
            if (!packed_out) try_import_slot(srf, sid, v_outputs[j], false, zc_outs[j], zc_out_ok[j], locked_outs[j]);
            if (!zc_out_ok[j]) {
                if (!srf && !(out_sids && out_sids[j])) {
                    release_io_unlocked(true, true);
                    release_owned();
                    if (err_msg) *err_msg = "cross-process multi-output IOSurfaceLookup unavailable";
                    return false;
                }
                if (j < n_out_args && v_buf_outs[j].buf_id == 0u) {
                    const uint32_t bytes = packed_out ? v_outputs.back().byte_off + v_outputs.back().byte_size : v_outputs[j].byte_size;
                    uint32_t bsz = std::max<uint32_t>(4096u, bytes);
                    if (st.rpc.alloc(st.sess, bsz, 0u, &v_buf_outs[j]) != 0) {
                        release_io_unlocked(true, true);
                        release_owned();
                        if (err_msg) *err_msg = "alloc staging output buf failed";
                        return false;
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < n_in; ++i) {
        if (!zc_in_ok[i]) {
            const auto &ri = v_inputs[i];
            if (!ri.layout.plain()) {
                const size_t need = ri.surface_rows() * ri.surface_row();
                std::vector<uint8_t> raw;
                bool read = false;
                if (eff_in_srf[i]) {
                    read = IOSurfaceGetAllocSize(eff_in_srf[i]) >= need;
                    if (read) {
                        IOSurfaceLock(eff_in_srf[i], kIOSurfaceLockReadOnly, nullptr);
                        ri.convert<false>(static_cast<uint8_t *>(IOSurfaceGetBaseAddress(eff_in_srf[i])), v_buf_ins[i].cpu_ptr);
                        IOSurfaceUnlock(eff_in_srf[i], kIOSurfaceLockReadOnly, nullptr);
                    }
                } else if (dsp_read_iosurface_bytes(in_sids[i], raw) && raw.size() >= need) {
                    ri.convert<false>(raw.data(), v_buf_ins[i].cpu_ptr);
                    read = true;
                }
                if (!read) {
                    {
                        std::lock_guard<std::mutex> lk(st.mu);
                        release_io_unlocked(true, true);
                    }
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                    if (err_msg) *err_msg = "converted input surface short read";
                    return false;
                }
                copy_bytes += need;
            } else if (eff_in_srf[i]) {
                if (ri.dtype == "pixel_buffer_bgra8") {
                    uint32_t H = ri.shape.size() >= 2 ? ri.shape[0] : (uint32_t)IOSurfaceGetHeight(eff_in_srf[i]);
                    uint32_t W = ri.shape.size() >= 2 ? ri.shape[1] : (uint32_t)IOSurfaceGetWidth(eff_in_srf[i]);
                    copy_bytes += iosurface_copy_to_bgra8(eff_in_srf[i], (uint8_t *)v_buf_ins[i].cpu_ptr, H, W);
                } else {
                    uint32_t lw = 0u, lrows = 0u;
                    logical_w_rows(ri, lw, lrows);
                    copy_bytes += iosurface_copy_to_f16(eff_in_srf[i], (uint16_t *)v_buf_ins[i].cpu_ptr, ri.elms, lw, lrows);
                }
            } else if (in_sids && in_sids[i]) {
                std::vector<uint8_t> raw;
                if (!dsp_read_iosurface_bytes(in_sids[i], raw)) {
                    {
                        std::lock_guard<std::mutex> lk(st.mu);
                        release_io_unlocked(true, true);
                    }
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                    if (err_msg) *err_msg = "cross-process input IOSurface read failed";
                    return false;
                }
                if (ri.dtype == "pixel_buffer_bgra8") {
                    if (raw.size() < ri.byte_size) {
                        {
                            std::lock_guard<std::mutex> lk(st.mu);
                            release_io_unlocked(true, true);
                        }
                        release_owned();
                        record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                        if (err_msg) *err_msg = "cross-process bgra8 input short read";
                        return false;
                    }
                    memcpy(v_buf_ins[i].cpu_ptr, raw.data(), ri.byte_size);
                    copy_bytes += ri.byte_size;
                } else {
                    uint32_t lw = 0u, lrows = 0u, bpr64 = 0u;
                    logical_w_rows(ri, lw, lrows);
                    if (core_use_bpr64(lw, lrows, raw.size(), bpr64)) {
                        const size_t min_need = static_cast<size_t>(lrows - 1u) * bpr64 + static_cast<size_t>(lw) * 2u;
                        if (raw.size() < min_need) {
                            {
                                std::lock_guard<std::mutex> lk(st.mu);
                                release_io_unlocked(true, true);
                            }
                            release_owned();
                            record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                            if (err_msg) *err_msg = "cross-process bpr64 input short read";
                            return false;
                        }
                        uint16_t *dst = (uint16_t *)v_buf_ins[i].cpu_ptr;
                        for (uint32_t r = 0u; r < lrows; ++r) {
                            memcpy(dst + (size_t)r * lw, raw.data() + (size_t)r * bpr64, (size_t)lw * 2u);
                            copy_bytes += (uint64_t)lw * 2u;
                        }
                    } else {
                        const size_t need = static_cast<size_t>(ri.elms) * 2u;
                        if (raw.size() < need) {
                            {
                                std::lock_guard<std::mutex> lk(st.mu);
                                release_io_unlocked(true, true);
                            }
                            release_owned();
                            record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                            if (err_msg) *err_msg = "cross-process input short read";
                            return false;
                        }
                        memcpy(v_buf_ins[i].cpu_ptr, raw.data(), need);
                        copy_bytes += need;
                    }
                }
            }
        }
    }

    int rc = 0;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        x1e_npu_arg_t args[kGraphArgumentCount] = {};
        args[0] = { nullptr, v_plan_len, v_buf_plan.buf_id, 0u };
        args[1] = { nullptr, plan->buf_wt.size, plan->buf_wt.buf_id, 0u };
        args[2] = { nullptr, v_buf_scratch.size, v_buf_scratch.buf_id, 0u };
        for (size_t i = 0; i < n_in; ++i) {
            uint32_t bid = zc_in_ok[i] ? zc_ins[i].buf_id : v_buf_ins[i].buf_id;
            size_t bsz = zc_in_ok[i] ? zc_ins[i].aligned_size : v_buf_ins[i].size;
            args[3u + i] = { nullptr, bsz, bid, 0u };
        }
        for (size_t j = 0; j < n_out_args; ++j) {
            uint32_t bid = zc_out_ok[j] ? zc_outs[j].buf_id : v_buf_outs[j].buf_id;
            size_t bsz = zc_out_ok[j] ? zc_outs[j].aligned_size : v_buf_outs[j].size;
            args[3u + n_in + j] = { nullptr, bsz, bid, 0u };
        }
        rc = st.rpc.invoke(st.sess, st.skel_mod,
                           X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, (uint32_t)(3u + n_in), (uint32_t)n_out_args),
                           args, 15000u);
        if (ane_log_enabled()) {
            fprintf(stderr, "[x1e-ane] exec rc=%d in0=(%llu vs exp=%u) outs=[", rc,
                    (unsigned long long)args[3].len, v_inputs[0].byte_size);
            for (size_t j = 0; j < n_out_args; ++j)
                fprintf(stderr, "%s%llu(exp=%u)", j ? "," : "",
                        (unsigned long long)args[3u + n_in + j].len, v_outputs[j].byte_size);
            fprintf(stderr, "]\n");
        }
    }

    const std::vector<uint8_t> used_zc_out = zc_out_ok;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        release_io_unlocked(true, true);
    }

    if (rc != 0) {
        release_owned();
        record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
        if (out_copy_bytes) *out_copy_bytes = copy_bytes;
        if (err_msg) *err_msg = "CDSP EXEC_GRAPH execution error";
        return false;
    }

    for (size_t j = 0; j < n_out; ++j) {
        if (raw_layouts && used_zc_out[j] && !eff_out_srf[j]) raw_layouts[j] = dsp_written_layout(j);
        if (!used_zc_out[j]) {
            uint8_t *staged = static_cast<uint8_t *>(v_buf_outs[packed_out ? 0u : j].cpu_ptr);
            if (staged && packed_out) staged += v_outputs[j].byte_off;
            if (!staged) {
                release_owned();
                record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                if (err_msg) *err_msg = "missing staging output buffer";
                return false;
            }
            uint32_t lw = 0u, lrows = 0u;
            logical_w_rows(v_outputs[j], lw, lrows);
            if (!v_outputs[j].layout.plain()) {
                const auto &ro = v_outputs[j];
                const size_t row = ro.surface_row(), rows = ro.surface_rows(), need = rows * row;
                size_t cap = 0u;
                bool wrote = false;
                if (eff_out_srf[j]) {
                    wrote = IOSurfaceGetAllocSize(eff_out_srf[j]) >= need;
                    if (wrote) {
                        IOSurfaceLock(eff_out_srf[j], 0, nullptr);
                        ro.convert<true>(static_cast<uint8_t *>(IOSurfaceGetBaseAddress(eff_out_srf[j])), staged);
                        IOSurfaceUnlock(eff_out_srf[j], 0, nullptr);
                    }
                } else {
                    std::vector<uint8_t> raw(need);
                    ro.convert<true>(raw.data(), staged);
                    wrote = dsp_write_iosurface_bytes(out_sids[j], raw.data(), need, &cap) && cap >= need;
                }
                if (!wrote) {
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                    if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                    if (err_msg) *err_msg = "converted output surface short write";
                    return false;
                }
                if (raw_layouts) raw_layouts[j] = {row / 2u, rows, need};
                copy_bytes += need;
            } else if (eff_out_srf[j]) {
                uint64_t wr = iosurface_copy_from_f16(eff_out_srf[j], (const uint16_t *)staged,
                                                      v_outputs[j].elms, lw, lrows);
                copy_bytes += wr;
                if (wr < static_cast<uint64_t>(v_outputs[j].elms) * 2u) {
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                    if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                    if (err_msg) *err_msg = "in-process output IOSurface short write";
                    return false;
                }
            } else if (out_sids && out_sids[j]) {
                size_t cap = 0u;
                uint32_t bpr64 = 0u;
                if (!dsp_query_iosurface_size(out_sids[j], cap) || cap == 0u) {
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                    if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                    if (err_msg) *err_msg = "cross-process output IOSurface size query failed";
                    return false;
                }
                std::vector<uint8_t> raw;
                const uint16_t *src = (const uint16_t *)staged;
                if (core_use_bpr64(lw, lrows, cap, bpr64)) {
                    const size_t min_need = static_cast<size_t>(lrows - 1u) * bpr64 + static_cast<size_t>(lw) * 2u;
                    if (cap < min_need) {
                        release_owned();
                        record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                        if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                        if (err_msg) *err_msg = "cross-process bpr64 output IOSurface too small";
                        return false;
                    }
                    raw.assign(std::min(cap, static_cast<size_t>(lrows) * bpr64), 0u);
                    for (uint32_t r = 0u; r < lrows; ++r) {
                        memcpy(raw.data() + (size_t)r * bpr64, src + (size_t)r * lw, (size_t)lw * 2u);
                    }
                } else {
                    const size_t need = static_cast<size_t>(v_outputs[j].elms) * 2u;
                    if (cap < need) {
                        release_owned();
                        record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                        if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                        if (err_msg) *err_msg = "cross-process output IOSurface capacity insufficient";
                        return false;
                    }
                    raw.resize(need);
                    memcpy(raw.data(), src, need);
                }
                size_t wrote_cap = 0u;
                if (raw.empty() || !dsp_write_iosurface_bytes(out_sids[j], raw.data(), raw.size(), &wrote_cap) ||
                    wrote_cap < raw.size()) {
                    release_owned();
                    record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                    if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                    if (err_msg) *err_msg = "cross-process output IOSurface write failed";
                    return false;
                }
                if (raw_layouts) raw_layouts[j] = {lw, lrows, raw.size()};
                copy_bytes += raw.size();
            } else {
                release_owned();
                record_bridge_stats(0u, 0u, nullptr, 0u, 1u, copy_bytes);
                if (out_copy_bytes) *out_copy_bytes = copy_bytes;
                if (err_msg) *err_msg = "missing output IOSurface handle";
                return false;
            }
        }
    }
    release_owned();
    record_bridge_stats(0u, 0u, nullptr, 1u, 0u, copy_bytes);
    if (out_copy_bytes) *out_copy_bytes = copy_bytes;
    return true;
}

[[maybe_unused]] static bool run_ane_request(id model, id request, NSError **err) {
    if (!model || !request) return false;
    uintptr_t key = (uintptr_t)(__bridge void *)model;
    std::shared_ptr<CompiledModelPlan> plan;
    {
        auto &st = g_state();
        std::lock_guard<std::mutex> lk(st.mu);
        auto it = st.models.find(key);
        if (it != st.models.end()) plan = it->second;
    }
    if (!plan) {
        NSURL *u = ((id(*)(id, SEL))objc_msgSend)(model, sel_registerName("modelURL"));
        plan = compile_mil_from_url(u);
        auto &st = g_state();
        std::lock_guard<std::mutex> lk(st.mu);
        st.models[key] = plan;
    }

    NSArray *ins = ((id(*)(id, SEL))objc_msgSend)(request, sel_registerName("inputArray"));
    NSArray *outs = ((id(*)(id, SEL))objc_msgSend)(request, sel_registerName("outputArray"));
    auto get_srf = [](id ioObj) -> IOSurfaceRef {
        return ((IOSurfaceRef(*)(id, SEL))objc_msgSend)(ioObj, sel_registerName("ioSurface"));
    };
    size_t n_in = (size_t)[ins count], n_out = (size_t)[outs count];
    std::vector<IOSurfaceRef> in_srfs(n_in, nullptr), out_srfs(n_out, nullptr);
    for (size_t i = 0; i < n_in; ++i) in_srfs[i] = get_srf(ins[i]);
    for (size_t j = 0; j < n_out; ++j) out_srfs[j] = get_srf(outs[j]);

    const char *err_msg = nullptr;
    if (!exec_plan_on_surfaces(plan, -1, in_srfs.data(), nullptr, n_in, out_srfs.data(), nullptr, n_out, nullptr, &err_msg)) {
        if (ane_log_enabled()) fprintf(stderr, "[x1e-ane] request fail: %s\n", err_msg ? err_msg : "(null)");
        if (err) {
            NSString *ns = err_msg ? [NSString stringWithUTF8String:err_msg] : @"CDSP EXEC_GRAPH execution error";
            *err = [NSError errorWithDomain:@"com.x1e.anebridge" code:-1
                                   userInfo:@{NSLocalizedDescriptionKey: ns ?: @"ANE error"}];
        }
        return false;
    }
    return true;
}

[[maybe_unused]] static bool run_plan_with_surface_ids(std::shared_ptr<CompiledModelPlan> &plan,
                                      const uint32_t *in_sids, size_t n_in,
                                      const uint32_t *out_sids, size_t n_out,
                                      uint64_t *out_copy_bytes,
                                      const char **err_msg,
                                      int proc_idx = -1, RawOutputLayout *raw_layouts = nullptr) {
    return exec_plan_on_surfaces(plan, proc_idx, nullptr, in_sids, n_in, nullptr, out_sids, n_out,
                                 out_copy_bytes, err_msg, raw_layouts);
}

static std::atomic<bool> g_surface_rw_unsupported{false};

[[maybe_unused]] static bool dsp_query_iosurface_size(uint32_t sid, size_t &out_aligned_bytes) {
    out_aligned_bytes = 0u;
    if (!sid) return false;
    auto &st = g_state();
    std::lock_guard<std::mutex> lk(st.mu);
    if (!st.ensure_dsp()) return false;
    if (st.rpc.surface_rw && !g_surface_rw_unsupported.load(std::memory_order_relaxed)) {
        uint64_t done = 0ULL, cap = 0ULL;
        int rc0 = st.rpc.surface_rw(st.sess, sid, 0, 0ULL, 0ULL, nullptr, &done, &cap);
        if (rc0 == 0 && cap > 0ULL && cap <= 512ULL * 1024ULL * 1024ULL) {
            out_aligned_bytes = static_cast<size_t>(cap);
            return true;
        }
        if (rc0 == -ENOTSUP) {
            g_surface_rw_unsupported.store(true, std::memory_order_relaxed);
        }
    }
    if (!st.rpc.import_iosurf) return false;
    x1e_npu_buf_t zc = {};
    if (st.rpc.import_iosurf(st.sess, sid, 0u, &zc) != 0 || zc.buf_id == 0u) return false;
    out_aligned_bytes = (size_t)zc.aligned_size;
    st.rpc.free_buf(st.sess, &zc);
    return out_aligned_bytes > 0u;
}

static bool dsp_xfer_iosurface_bytes_locked(BridgeState &st, uint32_t sid, bool is_read,
                                            std::vector<uint8_t> *read_out,
                                            const uint8_t *write_in, size_t write_len,
                                            size_t *out_cap) {
    if (out_cap) *out_cap = 0u;
    if (!sid || !st.ensure_dsp()) return false;

    if (st.rpc.surface_rw && !g_surface_rw_unsupported.load(std::memory_order_relaxed)) {
        uint64_t done = 0ULL, cap = 0ULL;
        if (is_read) {
            int rc0 = st.rpc.surface_rw(st.sess, sid, 0, 0ULL, 0ULL, nullptr, &done, &cap);
            if (rc0 == 0) {
                if (out_cap) *out_cap = (size_t)cap;
                if (cap == 0ULL || cap > 512ULL * 1024ULL * 1024ULL) return false;
                if (read_out) {
                    read_out->resize((size_t)cap);
                    int rc1 = st.rpc.surface_rw(st.sess, sid, 0, 0ULL, cap, read_out->data(), &done, &cap);
                    if (rc1 == 0) {
                        if (done < cap) read_out->resize((size_t)done);
                        return true;
                    }
                    if (rc1 == -ENOTSUP) g_surface_rw_unsupported.store(true, std::memory_order_relaxed);
                    else return false;
                } else {
                    return true;
                }
            } else if (rc0 == -ENOTSUP) {
                g_surface_rw_unsupported.store(true, std::memory_order_relaxed);
            }
        } else {
            int rcw = st.rpc.surface_rw(st.sess, sid, 1, 0ULL, (uint64_t)write_len,
                                        const_cast<uint8_t *>(write_in), &done, &cap);
            if (rcw == 0) {
                if (out_cap) *out_cap = (size_t)cap;
                return done == (uint64_t)write_len;
            }
            if (rcw == -ENOTSUP) g_surface_rw_unsupported.store(true, std::memory_order_relaxed);
            else return false;
        }
    }

    if (!st.rpc.import_iosurf) return false;
    x1e_npu_buf_t zc = {};
    if (st.rpc.import_iosurf(st.sess, sid, 0u, &zc) != 0 || zc.buf_id == 0u) return false;
    const size_t cap = (size_t)zc.aligned_size;
    if (out_cap) *out_cap = cap;
    if (cap == 0u || cap > 512u * 1024u * 1024u || (!is_read && write_len > cap)) {
        st.rpc.free_buf(st.sess, &zc);
        return false;
    }

    const uint32_t xfer_bytes = is_read ? (uint32_t)cap : (uint32_t)write_len;
    if (xfer_bytes == 0u) {
        if (read_out) read_out->clear();
        st.rpc.free_buf(st.sess, &zc);
        return true;
    }

    const size_t plan_sz = sizeof(x1e_npu_graph_hdr_t) +
                           2u * sizeof(x1e_npu_graph_tensor_t) +
                           sizeof(x1e_npu_graph_op_t);
    if (st.xfer_plan.buf_id == 0u) {
        if (st.rpc.alloc(st.sess, 4096u, 0u, &st.xfer_plan) != 0 || !st.xfer_plan.cpu_ptr) {
            st.rpc.free_buf(st.sess, &zc);
            return false;
        }
    }
    if (st.xfer_dummy.buf_id == 0u) {
        if (st.rpc.alloc(st.sess, 4096u, 0u, &st.xfer_dummy) != 0 || !st.xfer_dummy.cpu_ptr) {
            st.rpc.free_buf(st.sess, &zc);
            return false;
        }
        memset(st.xfer_dummy.cpu_ptr, 0, 4096u);
    }
    const size_t need_stage = std::max<size_t>(4096u, (size_t)xfer_bytes);
    if (st.xfer_stage.buf_id == 0u || st.xfer_stage.size < need_stage) {
        if (st.xfer_stage.buf_id != 0u) st.rpc.free_buf(st.sess, &st.xfer_stage);
        if (st.rpc.alloc(st.sess, (need_stage + 4095u) & ~4095ULL, 0u, &st.xfer_stage) != 0 ||
            !st.xfer_stage.cpu_ptr) {
            st.rpc.free_buf(st.sess, &zc);
            return false;
        }
    }

    if (!is_read) {
        memcpy(st.xfer_stage.cpu_ptr, write_in, xfer_bytes);
    }

    uint8_t *pb = static_cast<uint8_t *>(st.xfer_plan.cpu_ptr);
    memset(pb, 0, plan_sz);
    auto *hdr = reinterpret_cast<x1e_npu_graph_hdr_t *>(pb);
    hdr->magic = X1E_NPU_GRAPH_MAGIC;
    hdr->version = 1u;
    hdr->n_tensors = 2u;
    hdr->n_ops = 1u;
    hdr->arena_bytes = 0u;

    auto *ts = reinterpret_cast<x1e_npu_graph_tensor_t *>(pb + sizeof(*hdr));
    ts[0].loc = X1E_NPU_TLOC_EXT_BUF;
    ts[0].dtype = X1E_NPU_DTYPE_UINT8;
    ts[0].ext_idx = 3u;
    ts[0].byte_offset = 0u;
    ts[0].byte_size = xfer_bytes;
    ts[0].dims[0] = xfer_bytes; ts[0].dims[1] = 1u; ts[0].dims[2] = 1u; ts[0].dims[3] = 1u;

    ts[1] = ts[0];
    ts[1].ext_idx = 4u;

    auto *op = reinterpret_cast<x1e_npu_graph_op_t *>(pb + sizeof(*hdr) + 2u * sizeof(*ts));
    op->opcode = X1E_NPU_GOP_RESHAPE_CPY;
    op->n_inputs = 1u;
    op->in[0] = 0u;
    op->in[1] = op->in[2] = op->in[3] = 0xFFFFu;
    op->out = 1u;

    x1e_npu_arg_t args[5] = {};
    args[0] = { nullptr, plan_sz, st.xfer_plan.buf_id, 0u };
    args[1] = { nullptr, st.xfer_dummy.size, st.xfer_dummy.buf_id, 0u };
    args[2] = { nullptr, st.xfer_dummy.size, st.xfer_dummy.buf_id, 0u };
    if (is_read) {
        args[3] = { nullptr, zc.aligned_size, zc.buf_id, 0u };
        args[4] = { nullptr, st.xfer_stage.size, st.xfer_stage.buf_id, 0u };
    } else {
        args[3] = { nullptr, st.xfer_stage.size, st.xfer_stage.buf_id, 0u };
        args[4] = { nullptr, zc.aligned_size, zc.buf_id, 0u };
    }

    int rc = st.rpc.invoke(st.sess, st.skel_mod,
                           X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, 4u, 1u),
                           args, 5000u);
    if (rc == 0 && is_read && read_out) {
        read_out->resize(xfer_bytes);
        memcpy(read_out->data(), st.xfer_stage.cpu_ptr, xfer_bytes);
    }
    st.rpc.free_buf(st.sess, &zc);
    return rc == 0;
}

[[maybe_unused]] static bool dsp_read_iosurface_bytes(uint32_t sid, std::vector<uint8_t> &out_bytes) {
    auto &st = g_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return dsp_xfer_iosurface_bytes_locked(st, sid, true, &out_bytes, nullptr, 0u, nullptr);
}

[[maybe_unused]] static bool dsp_write_iosurface_bytes(uint32_t sid, const uint8_t *data, size_t len,
                                                       size_t *out_cap = nullptr) {
    auto &st = g_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return dsp_xfer_iosurface_bytes_locked(st, sid, false, nullptr, data, len, out_cap);
}

[[maybe_unused]] static std::shared_ptr<CompiledModelPlan> clone_compiled_plan_template(const CompiledModelPlan &src) {
    auto dst = std::make_shared<CompiledModelPlan>();
    dst->checked = src.checked;
    dst->supported = src.supported;
    dst->fail_reason = src.fail_reason;
    dst->base_path = src.base_path;
    dst->inputs = src.inputs;
    dst->outputs = src.outputs;
    dst->total_in_bytes = src.total_in_bytes;
    dst->total_out_bytes = src.total_out_bytes;
    dst->total_wt_bytes = src.total_wt_bytes;
    dst->total_ext_scratch_bytes = src.total_ext_scratch_bytes;
    dst->host_wt_init = src.host_wt_init;
    dst->prepacks = src.prepacks;
    dst->exec_plan = src.exec_plan;
    dst->proc_name = src.proc_name;
    /* Multi-proc plans: copy each procedure's descriptors and exec plan, never its DSP buffers. */
    for (const auto &sp : src.procs) {
        SubProc d;
        d.name = sp.name;
        d.aliases = sp.aliases;
        d.inputs = sp.inputs;
        d.outputs = sp.outputs;
        d.total_in_bytes = sp.total_in_bytes;
        d.total_out_bytes = sp.total_out_bytes;
        d.total_ext_scratch_bytes = sp.total_ext_scratch_bytes;
        d.exec_plan = sp.exec_plan;
        dst->procs.push_back(std::move(d));
    }
    return dst;
}

[[maybe_unused]] static std::string compute_plan_cache_id(const CompiledModelPlan &plan) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](const void *data, size_t len) {
        const uint8_t *b = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    };
    if (!plan.exec_plan.empty()) mix(plan.exec_plan.data(), plan.exec_plan.size());
    for (const auto &sp : plan.procs) {
        mix(sp.name.data(), sp.name.size());
        if (!sp.exec_plan.empty()) mix(sp.exec_plan.data(), sp.exec_plan.size());
    }
    if (!plan.host_wt_init.empty()) mix(plan.host_wt_init.data(), plan.host_wt_init.size());
    char buf[32];
    snprintf(buf, sizeof(buf), "x1e_%016llx", (unsigned long long)h);
    return std::string(buf);
}

static constexpr uint32_t kX1ePlanCacheMagic = 0x58314543u; /* 'X1EC' */
/* Bump whenever the compiled exec_plan format or the lowering changes. v6: NCHW KxK conv no
 * longer prepacks weights (v8 skel path); a v5 .x1ec still drives the old, ~4x slower path.
 * v7: odd-KW convs carry host-padded weights + X1E_NPU_CONV_FLAG_KW_PADDED (needs skel v9).
 * v9: multi-procedure (EnumeratedShapes) proc_name + procs[] serialization.
 * v29: 3x3 stride-1 convs use the implicit-GEMM weight layout + X1E_NPU_CONV_FLAG_IG3 (needs skel ABI 0x00010012).
 * v30: Espresso static convolution IG3 plans. */
static constexpr uint32_t kX1ePlanCacheVer   = 34u;

[[maybe_unused]] static bool save_plan_cache(const char *path, const CompiledModelPlan &plan) {
    if (!path || !plan.supported) return false;
    std::string tmp = std::string(path) + ".tmp";
    FILE *fp = fopen(tmp.c_str(), "wb");
    if (!fp) return false;

    auto wr = [&](const void *p, size_t sz) -> bool {
        return sz == 0u || fwrite(p, 1u, sz, fp) == sz;
    };
    auto wr_str = [&](const std::string &s) -> bool {
        uint32_t len = static_cast<uint32_t>(s.size());
        return wr(&len, sizeof(len)) && wr(s.data(), len);
    };
    auto wr_td = [&](const std::vector<RuntimeTensorDesc> &vec) -> bool {
        uint32_t n = static_cast<uint32_t>(vec.size());
        if (!wr(&n, sizeof(n))) return false;
        for (const auto &d : vec) {
            uint32_t rank = static_cast<uint32_t>(d.shape.size());
            if (!wr_str(d.name) || !wr_str(d.dtype)) return false;
            if (!wr(&rank, sizeof(rank)) || !wr(d.shape.data(), rank * sizeof(uint32_t))) return false;
            if (!wr(&d.elms, sizeof(d.elms)) || !wr(&d.byte_off, sizeof(d.byte_off)) ||
                !wr(&d.byte_size, sizeof(d.byte_size))) return false;
            uint8_t bpr64_flag = d.dsp_handles_bpr64 ? 1u : 0u;
            if (!wr(&bpr64_flag, sizeof(bpr64_flag))) return false;
        }
        return true;
    };

    uint32_t magic = kX1ePlanCacheMagic, ver = kX1ePlanCacheVer;
    uint32_t nPre = static_cast<uint32_t>(plan.prepacks.size());
    uint32_t wtSz = static_cast<uint32_t>(plan.host_wt_init.size());
    uint32_t epSz = static_cast<uint32_t>(plan.exec_plan.size());
    uint32_t nProcs = static_cast<uint32_t>(plan.procs.size());
    bool ok = wr(&magic, sizeof(magic)) && wr(&ver, sizeof(ver)) &&
              wr(&plan.total_in_bytes, sizeof(plan.total_in_bytes)) &&
              wr(&plan.total_out_bytes, sizeof(plan.total_out_bytes)) &&
              wr(&plan.total_wt_bytes, sizeof(plan.total_wt_bytes)) &&
              wr(&plan.total_ext_scratch_bytes, sizeof(plan.total_ext_scratch_bytes)) &&
              wr_td(plan.inputs) && wr_td(plan.outputs) &&
              wr(&nPre, sizeof(nPre)) && wr(plan.prepacks.data(), nPre * sizeof(CompiledModelPlan::PrepackJob)) &&
              wr(&wtSz, sizeof(wtSz)) && wr(plan.host_wt_init.data(), wtSz) &&
              wr(&epSz, sizeof(epSz)) && wr(plan.exec_plan.data(), epSz) &&
              wr_str(plan.proc_name) && wr(&nProcs, sizeof(nProcs));
    for (uint32_t pi = 0u; ok && pi < nProcs; ++pi) {
        const auto &sp = plan.procs[pi];
        uint32_t nAliases = static_cast<uint32_t>(sp.aliases.size());
        uint32_t spEpSz = static_cast<uint32_t>(sp.exec_plan.size());
        ok = wr_str(sp.name) && wr(&nAliases, sizeof(nAliases));
        for (uint32_t ai = 0u; ok && ai < nAliases; ++ai) ok = wr_str(sp.aliases[ai]);
        ok = ok &&
             wr(&sp.total_in_bytes, sizeof(sp.total_in_bytes)) &&
             wr(&sp.total_out_bytes, sizeof(sp.total_out_bytes)) &&
             wr(&sp.total_ext_scratch_bytes, sizeof(sp.total_ext_scratch_bytes)) &&
             wr_td(sp.inputs) && wr_td(sp.outputs) &&
             wr(&spEpSz, sizeof(spEpSz)) && wr(sp.exec_plan.data(), spEpSz);
    }
    fclose(fp);
    if (!ok || rename(tmp.c_str(), path) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

[[maybe_unused]] static std::shared_ptr<CompiledModelPlan> load_plan_cache(const char *path) {
    if (!path) return nullptr;
    FILE *fp = fopen(path, "rb");
    if (!fp) return nullptr;

    auto rd = [&](void *p, size_t sz) -> bool {
        return sz == 0u || fread(p, 1u, sz, fp) == sz;
    };
    auto rd_str = [&](std::string &s, uint32_t max_len = 4096u) -> bool {
        uint32_t len = 0u;
        if (!rd(&len, sizeof(len)) || len > max_len) return false;
        s.resize(len);
        return len == 0u || rd(&s[0], len);
    };
    auto rd_td = [&](std::vector<RuntimeTensorDesc> &vec) -> bool {
        uint32_t n = 0u;
        if (!rd(&n, sizeof(n)) || n > 1024u) return false;
        vec.resize(n);
        for (uint32_t i = 0u; i < n; ++i) {
            uint32_t rank = 0u;
            if (!rd_str(vec[i].name, 4096u) || !rd_str(vec[i].dtype, 256u)) return false;
            if (!rd(&rank, sizeof(rank)) || rank > 16u) return false;
            vec[i].shape.resize(rank);
            if (!rd(vec[i].shape.data(), rank * sizeof(uint32_t))) return false;
            if (!rd(&vec[i].elms, sizeof(vec[i].elms)) || !rd(&vec[i].byte_off, sizeof(vec[i].byte_off)) ||
                !rd(&vec[i].byte_size, sizeof(vec[i].byte_size))) return false;
            uint8_t bpr64_flag = 0u;
            if (!rd(&bpr64_flag, sizeof(bpr64_flag))) return false;
            vec[i].dsp_handles_bpr64 = (bpr64_flag != 0u);
        }
        return true;
    };

    uint32_t magic = 0u, ver = 0u, nPre = 0u, wtSz = 0u, epSz = 0u, nProcs = 0u;
    auto plan = std::make_shared<CompiledModelPlan>();
    bool ok = rd(&magic, sizeof(magic)) && rd(&ver, sizeof(ver)) &&
              magic == kX1ePlanCacheMagic && ver == kX1ePlanCacheVer &&
              rd(&plan->total_in_bytes, sizeof(plan->total_in_bytes)) &&
              rd(&plan->total_out_bytes, sizeof(plan->total_out_bytes)) &&
              rd(&plan->total_wt_bytes, sizeof(plan->total_wt_bytes)) &&
              rd(&plan->total_ext_scratch_bytes, sizeof(plan->total_ext_scratch_bytes)) &&
              rd_td(plan->inputs) && rd_td(plan->outputs) &&
              rd(&nPre, sizeof(nPre)) && nPre <= 65536u;
    if (ok) {
        plan->prepacks.resize(nPre);
        ok = rd(plan->prepacks.data(), nPre * sizeof(CompiledModelPlan::PrepackJob)) &&
             rd(&wtSz, sizeof(wtSz)) && wtSz <= (512u << 20);
    }
    if (ok) {
        plan->host_wt_init.resize(wtSz);
        ok = rd(plan->host_wt_init.data(), wtSz) &&
             rd(&epSz, sizeof(epSz)) && epSz <= (64u << 20);
    }
    if (ok) {
        plan->exec_plan.resize(epSz);
        ok = rd(plan->exec_plan.data(), epSz) &&
             rd_str(plan->proc_name, 4096u) &&
             rd(&nProcs, sizeof(nProcs)) && nProcs <= 256u;
    }
    if (ok && nProcs > 0u) {
        plan->procs.resize(nProcs);
        for (uint32_t pi = 0u; ok && pi < nProcs; ++pi) {
            auto &sp = plan->procs[pi];
            uint32_t nAliases = 0u, spEpSz = 0u;
            ok = rd_str(sp.name, 4096u) && rd(&nAliases, sizeof(nAliases)) && nAliases <= 256u;
            if (ok) {
                sp.aliases.resize(nAliases);
                for (uint32_t ai = 0u; ok && ai < nAliases; ++ai) ok = rd_str(sp.aliases[ai], 4096u);
            }
            ok = ok &&
                 rd(&sp.total_in_bytes, sizeof(sp.total_in_bytes)) &&
                 rd(&sp.total_out_bytes, sizeof(sp.total_out_bytes)) &&
                 rd(&sp.total_ext_scratch_bytes, sizeof(sp.total_ext_scratch_bytes)) &&
                 rd_td(sp.inputs) && rd_td(sp.outputs) &&
                 rd(&spEpSz, sizeof(spEpSz)) && spEpSz <= (64u << 20);
            if (ok) {
                sp.exec_plan.resize(spEpSz);
                ok = rd(sp.exec_plan.data(), spEpSz);
            }
        }
    }
    fclose(fp);
    if (!ok) return nullptr;
    plan->checked = true;
    plan->supported = true;
    return plan;
}

} // namespace x1e_ane
