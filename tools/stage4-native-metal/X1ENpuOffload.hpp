/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * X1ENpuOffload.hpp: Optional Hexagon v73 CDSP heterogeneous offload hooks for
 * NativeAdrenoMetalV2 (macOS 27 arm64e).
 *
 * Safety invariants:
 *   - NEVER activates in WindowServer / Dock / Finder / loginwindow / core UI daemons.
 *   - Disabled unless `NM_V2_NPU_OFFLOAD=1` (explicit runtime switch).
 *   - Weakly loads `/usr/local/lib/libcdsprpc.dylib` via dlopen(RTLD_LAZY).
 *   - Zero-risk fallback: any unsupported dtype, layout, small shape, or prior
 *     uncommitted GPU work in the same commandBuffer falls through untouched to Metal GPU.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <objc/message.h>
#include <objc/runtime.h>
#include <set>
#include <sstream>
#include <string>
#include <time.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace x1e_metal_npu {

#define X1E_NPU_SKEL_METHOD_GEMM_FP16 1u
#define X1E_NPU_SKEL_SCALARS_MAKE(m, inb, outb) \
    ((((uint32_t)(m) & 0x1Fu) << 24) | (((uint32_t)(inb) & 0xFFu) << 16) | (((uint32_t)(outb) & 0xFFu) << 8))

struct x1e_npu_session;
typedef struct x1e_npu_session x1e_npu_session_t;

typedef struct {
    uint32_t buf_id;
    uint32_t cpu_token;
    uint64_t size;
    uint64_t aligned_size;
    uint64_t dsp_iova;
    void    *cpu_ptr;
    int      owned;
} x1e_npu_buf_t;

typedef struct {
    void    *ptr;
    uint64_t len;
    uint32_t buf_id;
    uint32_t offset;
} x1e_npu_arg_t;

struct NpuRpcApi {
    void *dl = nullptr;
    int (*open)(x1e_npu_session_t **, int) = nullptr;
    void (*close)(x1e_npu_session_t *) = nullptr;
    int (*alloc)(x1e_npu_session_t *, size_t, int, x1e_npu_buf_t *) = nullptr;
    int (*alloc_flags)(x1e_npu_session_t *, size_t, uint32_t, x1e_npu_buf_t *) = nullptr;
    int (*import_buf)(x1e_npu_session_t *, void *, size_t, x1e_npu_buf_t *) = nullptr;
    void (*free_buf)(x1e_npu_session_t *, x1e_npu_buf_t *) = nullptr;
    int (*module_open)(x1e_npu_session_t *, const char *, uint32_t *, char *, size_t) = nullptr;
    int (*module_close)(x1e_npu_session_t *, uint32_t) = nullptr;
    int (*invoke)(x1e_npu_session_t *, uint32_t, uint32_t, const x1e_npu_arg_t *, uint32_t) = nullptr;
    int (*perf_vote)(x1e_npu_session_t *, int, uint32_t) = nullptr;
};

static inline bool proc_is_excluded() {
    const char *prog = getprogname();
    if (!prog) return true;
    static const char *const kExcluded[] = {
        "WindowServer", "Dock", "Finder", "loginwindow", "SystemUIServer",
        "ControlCenter", "NotificationCenter", "MTLCompilerService"
    };
    for (const char *p : kExcluded) {
        if (strcmp(prog, p) == 0) return true;
    }
    return false;
}

static inline bool offload_enabled() {
    static int sEn = -1;
    if (sEn >= 0) return sEn != 0;
    if (proc_is_excluded()) {
        sEn = 0;
        return false;
    }
    const char *e = getenv("NM_V2_NPU_OFFLOAD");
    sEn = (e && e[0] == '1') ? 1 : 0;
    return sEn != 0;
}

static inline bool stats_enabled() {
    static int sSt = -1;
    if (sSt < 0) {
        const char *e = getenv("X1E_NPU_OFFLOAD_STATS");
        sSt = (e && e[0] == '1') ? 1 : 0;
    }
    return sSt != 0;
}

static inline bool trace_graph_enabled() {
    static int sTr = -1;
    if (sTr >= 0) return sTr != 0;
    if (proc_is_excluded()) {
        sTr = 0;
        return false;
    }
    const char *e = getenv("NM_V2_NPU_TRACE_GRAPH");
    sTr = (e && e[0] == '1') ? 1 : 0;
    return sTr != 0;
}

static inline double monotonic_ms_now() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static inline std::string mps_dtype_name(uint32_t dt, uint32_t *outElemBytes = nullptr) {
    uint32_t eb = 0;
    const char *name = nullptr;
    switch (dt) {
        case 0x10000020u: name = "fp32"; eb = 4u; break;
        case 0x10000010u: name = "fp16"; eb = 2u; break;
        case 0x10000008u: name = "bf16_or_fp8"; eb = 2u; break;
        case 0x20000020u: name = "i32"; eb = 4u; break;
        case 0x20000010u: name = "i16"; eb = 2u; break;
        case 0x20000008u: name = "i8"; eb = 1u; break;
        case 0x00000020u: name = "u32"; eb = 4u; break;
        case 0x00000010u: name = "u16"; eb = 2u; break;
        case 0x00000008u: name = "u8"; eb = 1u; break;
        case 0x00000001u: name = "bool"; eb = 1u; break;
        default: break;
    }
    if (!name) {
        eb = ((dt & 0xFFu) + 7u) / 8u;
        if (eb == 0u) eb = 4u;
        if (outElemBytes) *outElemBytes = eb;
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%x", dt);
        return std::string(buf);
    }
    if (outElemBytes) *outElemBytes = eb;
    return std::string(name);
}

static inline std::string mps_shape_str(id shapeArr, uint64_t *outElms = nullptr) {
    if (outElms) *outElms = 0u;
    if (!shapeArr) return "null";
    const NSUInteger cnt = ((NSUInteger(*)(id, SEL))objc_msgSend)(shapeArr, sel_registerName("count"));
    if (cnt == 0u) {
        if (outElms) *outElms = 1u;
        return "[]";
    }
    std::ostringstream oss;
    oss << "[";
    uint64_t prod = 1u;
    bool valid_prod = true;
    SEL sObjAtIdx = sel_registerName("objectAtIndex:");
    SEL sLongLong = sel_registerName("longLongValue");
    for (NSUInteger i = 0; i < cnt; ++i) {
        if (i) oss << ",";
        id num = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(shapeArr, sObjAtIdx, i);
        long long v = num ? ((long long(*)(id, SEL))objc_msgSend)(num, sLongLong) : -1;
        oss << v;
        if (v > 0 && valid_prod) {
            prod *= (uint64_t)v;
        } else {
            valid_prod = false;
        }
    }
    oss << "]";
    if (outElms) *outElms = valid_prod ? prod : 0u;
    return oss.str();
}

static inline std::string mps_tensor_desc(id tensor, uint64_t *outElms = nullptr, uint32_t *outDt = nullptr) {
    if (!tensor) {
        if (outElms) *outElms = 0u;
        if (outDt) *outDt = 0u;
        return "null";
    }
    SEL sShape = sel_registerName("shape");
    SEL sDt = sel_registerName("dataType");
    id sh = [tensor respondsToSelector:sShape] ? ((id(*)(id, SEL))objc_msgSend)(tensor, sShape) : nil;
    uint32_t dt = [tensor respondsToSelector:sDt] ? ((uint32_t(*)(id, SEL))objc_msgSend)(tensor, sDt) : 0u;
    if (outDt) *outDt = dt;
    return mps_shape_str(sh, outElms) + "@" + mps_dtype_name(dt);
}

static inline std::vector<int64_t> mps_shape_vec(id shapeArr) {
    std::vector<int64_t> dims;
    if (!shapeArr) return dims;
    const NSUInteger cnt = ((NSUInteger(*)(id, SEL))objc_msgSend)(shapeArr, sel_registerName("count"));
    SEL sObjAtIdx = sel_registerName("objectAtIndex:");
    SEL sLongLong = sel_registerName("longLongValue");
    dims.reserve(cnt);
    for (NSUInteger i = 0; i < cnt; ++i) {
        id num = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(shapeArr, sObjAtIdx, i);
        dims.push_back(num ? ((long long(*)(id, SEL))objc_msgSend)(num, sLongLong) : -1);
    }
    return dims;
}

enum class MpsOpKind {
    Placeholder = 0,
    ConstData,
    ConstScalar,
    Conv2D,
    DWConv2D,
    Add,
    Sub,
    Mul,
    Div,
    ReLU,
    Tanh,
    Clamp,
    Min,
    LessThan,
    Select,
    BatchNorm,
    AvgPool2D,
    MaxPool2D,
    Pad,
    Concat,
    Slice,
    Reshape,
    Resize,
    DepthToSpace2D,
    SoftMax,
};

static inline const char *mps_op_kind_name(MpsOpKind k) {
    switch (k) {
        case MpsOpKind::Placeholder:    return "Placeholder";
        case MpsOpKind::ConstData:      return "ConstData";
        case MpsOpKind::ConstScalar:    return "ConstScalar";
        case MpsOpKind::Conv2D:         return "Conv2D";
        case MpsOpKind::DWConv2D:       return "DWConv2D";
        case MpsOpKind::Add:            return "Add";
        case MpsOpKind::Sub:            return "Sub";
        case MpsOpKind::Mul:            return "Mul";
        case MpsOpKind::Div:            return "Div";
        case MpsOpKind::ReLU:           return "ReLU";
        case MpsOpKind::Tanh:           return "Tanh";
        case MpsOpKind::Clamp:          return "Clamp";
        case MpsOpKind::Min:            return "Min";
        case MpsOpKind::LessThan:       return "LessThan";
        case MpsOpKind::Select:         return "Select";
        case MpsOpKind::BatchNorm:      return "BatchNorm";
        case MpsOpKind::AvgPool2D:      return "AvgPool2D";
        case MpsOpKind::MaxPool2D:      return "MaxPool2D";
        case MpsOpKind::Pad:            return "Pad";
        case MpsOpKind::Concat:         return "Concat";
        case MpsOpKind::Slice:          return "Slice";
        case MpsOpKind::Reshape:        return "Reshape";
        case MpsOpKind::Resize:         return "Resize";
        case MpsOpKind::DepthToSpace2D: return "DepthToSpace2D";
        case MpsOpKind::SoftMax:        return "SoftMax";
    }
    return "Unknown";
}

struct RecordedConst {
    std::vector<int64_t> shape;
    uint32_t dataType = 0;
    uint64_t byte_size = 0;
    bool is_scalar = false;
    double scalar_val = 0.0;
    std::vector<uint8_t> bytes;
};

struct RecordedOp {
    MpsOpKind kind = MpsOpKind::Placeholder;
    uintptr_t out_tensor = 0;
    std::vector<uintptr_t> in_tensors;
    std::vector<int64_t> out_shape;
    uint32_t out_dtype = 0;

    // Conv2D / DWConv2D / Pool
    uint32_t kW = 0, kH = 0;
    uint32_t sx = 1, sy = 1, dx = 1, dy = 1, groups = 1;
    uint32_t pL = 0, pR = 0, pT = 0, pB = 0;
    uint32_t padStyle = 0, dataLayout = 0, weightsLayout = 0;

    // Pad
    int64_t padMode = 0;
    int64_t leftPad[4] = {0, 0, 0, 0};
    int64_t rightPad[4] = {0, 0, 0, 0};
    double padConstVal = 0.0;

    // Concat / SoftMax / Slice
    int64_t axis = 0;
    int64_t sliceStart = 0, sliceLen = 0;

    // Resize
    int64_t resizeH = 0, resizeW = 0;
    uint32_t resizeMode = 0;
    bool centerResult = false, alignCorners = false;

    // DepthToSpace2D
    uint32_t wAxis = 0, hAxis = 0, dAxis = 0, blockSize = 0;
    bool usePixelShuffle = false;

    // BatchNorm
    float epsilon = 0.0f;
};

struct CompiledMpsGraph;

struct RecordedGraph {
    uint32_t id = 0;
    std::string api;
    bool dumped = false;
    uint64_t calls = 0;
    double sum_ms = 0.0;
    double min_ms = 1e30;
    double max_ms = 0.0;
    uint64_t npu_calls = 0;
    double npu_sum_ms = 0.0;
    std::mutex mu;
    std::vector<RecordedOp> ops;
    std::unordered_map<uintptr_t, RecordedConst> consts;
    std::shared_ptr<CompiledMpsGraph> compiled;
};

static char kGraphRecAssocKey = 0;
static char kTensorDataBufAssocKey = 0;
static std::atomic<uint32_t> gNextGraphRecId{1};

} // namespace x1e_metal_npu

@interface X1EMpsGraphRecBox : NSObject {
@public
    std::shared_ptr<x1e_metal_npu::RecordedGraph> rec;
}
@end

@implementation X1EMpsGraphRecBox
- (void)dealloc {
    if (x1e_metal_npu::trace_graph_enabled() && rec && rec->calls > 0u) {
        const double avg = rec->sum_ms / (double)rec->calls;
        fprintf(stderr,
                "[NM-MPS-TRACE] DEALLOC GRAPH#%u api=%s calls=%llu sum_ms=%.2f avg_ms=%.3f min_ms=%.3f max_ms=%.3f rec_ops=%zu\n",
                rec->id, rec->api.c_str(), (unsigned long long)rec->calls,
                rec->sum_ms, avg, rec->min_ms, rec->max_ms, rec->ops.size());
        fflush(stderr);
    }
    if ((x1e_metal_npu::stats_enabled() || x1e_metal_npu::offload_enabled()) && rec && rec->npu_calls > 0u) {
        fprintf(stderr,
                "[NM-V2-NPU] DEALLOC GRAPH#%u npu_calls=%llu npu_sum_ms=%.2f npu_avg_ms=%.3f\n",
                rec->id, (unsigned long long)rec->npu_calls, rec->npu_sum_ms,
                rec->npu_sum_ms / (double)rec->npu_calls);
        fflush(stderr);
    }
}
@end

@interface X1EMpsGraphRecBox (X1EMpsTensorDataHook)
- (id)initX1eWithMTLBuffer:(id<MTLBuffer>)buf shape:(id)shape dataType:(uint32_t)dt;
- (id)initX1eWithMTLBuffer:(id<MTLBuffer>)buf shape:(id)shape dataType:(uint32_t)dt rowBytes:(NSUInteger)rb;
@end

@implementation X1EMpsGraphRecBox (X1EMpsTensorDataHook)
- (id)initX1eWithMTLBuffer:(id<MTLBuffer>)buf shape:(id)shape dataType:(uint32_t)dt {
    id res = [self initX1eWithMTLBuffer:buf shape:shape dataType:dt];
    if (res && buf) {
        objc_setAssociatedObject(res, &x1e_metal_npu::kTensorDataBufAssocKey, buf, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return res;
}
- (id)initX1eWithMTLBuffer:(id<MTLBuffer>)buf shape:(id)shape dataType:(uint32_t)dt rowBytes:(NSUInteger)rb {
    id res = [self initX1eWithMTLBuffer:buf shape:shape dataType:dt rowBytes:rb];
    if (res && buf) {
        objc_setAssociatedObject(res, &x1e_metal_npu::kTensorDataBufAssocKey, buf, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return res;
}
@end

namespace x1e_metal_npu {

static inline std::shared_ptr<RecordedGraph> get_or_create_graph_rec(id graph) {
    if (!graph) return nullptr;
    X1EMpsGraphRecBox *box = objc_getAssociatedObject(graph, &kGraphRecAssocKey);
    if (!box) {
        box = [[X1EMpsGraphRecBox alloc] init];
        box->rec = std::make_shared<RecordedGraph>();
        box->rec->id = gNextGraphRecId.fetch_add(1u, std::memory_order_relaxed);
        objc_setAssociatedObject(graph, &kGraphRecAssocKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return box->rec;
}

struct CachedMap {
    x1e_npu_buf_t buf{};
    size_t bytes = 0;
    std::list<uintptr_t>::iterator it;
};

class NpuOffloadCtx {
public:
    std::mutex mu;
    bool inited = false;
    bool ready = false;
    NpuRpcApi api{};
    x1e_npu_session_t *sess = nullptr;
    uint32_t skel = 0;
    x1e_npu_buf_t scratch_a{};
    x1e_npu_buf_t scratch_b{};
    x1e_npu_buf_t scratch_c{};

    size_t map_bytes = 0;
    size_t max_map_bytes = 256ULL << 20;
    std::list<uintptr_t> lru;
    std::unordered_map<uintptr_t, CachedMap> map_cache;

    std::atomic<uint64_t> matmul_hits{0};
    std::atomic<uint64_t> matmul_fallbacks{0};
    std::atomic<uint64_t> mpsgraph_seen{0};
    std::atomic<uint64_t> fb_dirty_cb{0};
    std::atomic<uint64_t> fb_param{0};
    std::atomic<uint64_t> fb_shape{0};
    std::atomic<uint64_t> fb_storage{0};
    std::atomic<uint64_t> fb_dtype{0};
    std::atomic<uint64_t> fb_layout{0};
    std::atomic<uint64_t> fb_rpc{0};

    struct GraphTraceRec {
        uint32_t id = 0;
        std::string api;
        uint64_t calls = 0;
        double sum_ms = 0.0;
        double min_ms = 1e30;
        double max_ms = 0.0;
    };
    std::mutex trace_mu;
    std::unordered_map<uintptr_t, GraphTraceRec> graph_traces;
    std::map<std::string, uint64_t> matmul_traces;
    uint32_t next_graph_id = 1;

    static NpuOffloadCtx & instance() {
        static NpuOffloadCtx s;
        return s;
    }

    bool ensure_ready_locked() {
        if (inited) return ready;
        inited = true;
        api.dl = dlopen("/usr/local/lib/libcdsprpc.dylib", RTLD_LAZY);
        if (!api.dl) return false;
        api.open         = (decltype(api.open))dlsym(api.dl, "x1e_npu_open");
        api.close        = (decltype(api.close))dlsym(api.dl, "x1e_npu_close");
        api.alloc        = (decltype(api.alloc))dlsym(api.dl, "x1e_npu_alloc");
        api.alloc_flags  = (decltype(api.alloc_flags))dlsym(api.dl, "x1e_npu_alloc_flags");
        api.import_buf   = (decltype(api.import_buf))dlsym(api.dl, "x1e_npu_import");
        api.free_buf     = (decltype(api.free_buf))dlsym(api.dl, "x1e_npu_free");
        api.module_open  = (decltype(api.module_open))dlsym(api.dl, "x1e_npu_module_open");
        api.module_close = (decltype(api.module_close))dlsym(api.dl, "x1e_npu_module_close");
        api.invoke       = (decltype(api.invoke))dlsym(api.dl, "x1e_npu_invoke");
        api.perf_vote    = (decltype(api.perf_vote))dlsym(api.dl, "x1e_npu_perf_vote");
        if (!api.open || !api.alloc || !api.free_buf || !api.module_open || !api.invoke) return false;
        if (api.open(&sess, 1) != 0 || !sess) return false;
        if (api.perf_vote) api.perf_vote(sess, 1, 8);
        char err[128] = {0};
        if (api.module_open(sess, "file:///libx1e_npu_skel.so?x1e_npu_skel_handle_invoke",
                            &skel, err, sizeof(err)) != 0 || !skel) {
            if (api.perf_vote) api.perf_vote(sess, 0, 0);
            api.close(sess);
            sess = nullptr;
            return false;
        }
        api.alloc(sess, 8ULL << 20, 0, &scratch_a);
        api.alloc(sess, 8ULL << 20, 0, &scratch_b);
        api.alloc(sess, 8ULL << 20, 0, &scratch_c);
        ready = (scratch_a.buf_id && scratch_b.buf_id && scratch_c.buf_id);
        return ready;
    }

    bool ensure_scratch(x1e_npu_buf_t & b, size_t need) {
        if (b.buf_id && b.size >= need) return true;
        if (b.buf_id) api.free_buf(sess, &b);
        return api.alloc(sess, (need + 4095ULL) & ~4095ULL, 0, &b) == 0;
    }

    ~NpuOffloadCtx() {
        if (stats_enabled() && (matmul_hits.load() || matmul_fallbacks.load() || mpsgraph_seen.load())) {
            fprintf(stderr,
                    "[NM-V2-NPU] matmul_hits=%llu fallbacks=%llu mpsgraph_seen=%llu "
                    "(dirty_cb=%llu param=%llu shape=%llu storage=%llu dtype=%llu layout=%llu rpc=%llu)\n",
                    (unsigned long long)matmul_hits.load(),
                    (unsigned long long)matmul_fallbacks.load(),
                    (unsigned long long)mpsgraph_seen.load(),
                    (unsigned long long)fb_dirty_cb.load(),
                    (unsigned long long)fb_param.load(),
                    (unsigned long long)fb_shape.load(),
                    (unsigned long long)fb_storage.load(),
                    (unsigned long long)fb_dtype.load(),
                    (unsigned long long)fb_layout.load(),
                    (unsigned long long)fb_rpc.load());
        }
        if (trace_graph_enabled()) {
            std::lock_guard<std::mutex> tlk(trace_mu);
            for (const auto & kv : matmul_traces) {
                fprintf(stderr, "[NM-MPS-TRACE] FINAL MATMUL %s calls=%llu\n",
                        kv.first.c_str(), (unsigned long long)kv.second);
            }
            fflush(stderr);
        }
        std::lock_guard<std::mutex> lk(mu);
        if (!sess) return;
        for (auto & kv : map_cache) api.free_buf(sess, &kv.second.buf);
        map_cache.clear();
        lru.clear();
        if (scratch_a.buf_id) api.free_buf(sess, &scratch_a);
        if (scratch_b.buf_id) api.free_buf(sess, &scratch_b);
        if (scratch_c.buf_id) api.free_buf(sess, &scratch_c);
        if (skel && api.module_close) api.module_close(sess, skel);
        if (api.perf_vote) api.perf_vote(sess, 0, 0);
        api.close(sess);
        sess = nullptr;
    }
};

static void (*orig_mps_matmul_encode)(id, SEL, id, id, id, id) = nullptr;
static void (*orig_mps_nd_matmul_encode)(id, SEL, id, id, id) = nullptr;
static void (*orig_mps_graph_run)(id, SEL, id, id, id, id) = nullptr;
static id   (*orig_mps_graph_run_tensors)(id, SEL, id, id, id, id) = nullptr;
static void (*orig_mps_graph_run_async)(id, SEL, id, id, id, id, id) = nullptr;
static id   (*orig_mps_graph_run_async_tensors)(id, SEL, id, id, id, id, id) = nullptr;

static inline std::string mps_tensordata_buf_desc(id td) {
    if (!td) return "buf=none";
    id<MTLBuffer> buf = objc_getAssociatedObject(td, &kTensorDataBufAssocKey);
    if (!buf) return "buf=none";
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "buf_len=%lu storage=%lu",
             (unsigned long)buf.length, (unsigned long)buf.storageMode);
    return std::string(tmp);
}

static inline void trace_mpsgraph_dump_and_record(
    id graph, const char *api, id feeds, id targetTensors, id resultsDict, id execDesc, double elapsed_ms) {
    if (!trace_graph_enabled() || !graph) return;
    auto rec = get_or_create_graph_rec(graph);
    if (!rec) return;
    std::lock_guard<std::mutex> lk(rec->mu);

    const bool first_seen = !rec->dumped;
    if (first_seen) {
        rec->dumped = true;
        rec->api = api ? api : "?";
    }
    rec->calls++;
    rec->sum_ms += elapsed_ms;
    if (elapsed_ms < rec->min_ms) rec->min_ms = elapsed_ms;
    if (elapsed_ms > rec->max_ms) rec->max_ms = elapsed_ms;

    if (first_seen) {
        const uintptr_t gkey = (uintptr_t)(__bridge void *)graph;
        int wait_comp = -1;
        SEL sWaitComp = sel_registerName("waitUntilCompleted");
        if (execDesc && [execDesc respondsToSelector:sWaitComp]) {
            wait_comp = ((BOOL(*)(id, SEL))objc_msgSend)(execDesc, sWaitComp) ? 1 : 0;
        }

        std::vector<id> roots;
        SEL sAllKeys = sel_registerName("allKeys");
        SEL sCount = sel_registerName("count");
        SEL sObjAtIdx = sel_registerName("objectAtIndex:");
        if (resultsDict && [resultsDict respondsToSelector:sAllKeys]) {
            id keys = ((id(*)(id, SEL))objc_msgSend)(resultsDict, sAllKeys);
            if (keys && [keys respondsToSelector:sCount]) {
                const NSUInteger n = ((NSUInteger(*)(id, SEL))objc_msgSend)(keys, sCount);
                for (NSUInteger i = 0; i < n; ++i) {
                    id k = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(keys, sObjAtIdx, i);
                    if (k) roots.push_back(k);
                }
            }
        }
        if (targetTensors && [targetTensors respondsToSelector:sCount]) {
            const NSUInteger n = ((NSUInteger(*)(id, SEL))objc_msgSend)(targetTensors, sCount);
            for (NSUInteger i = 0; i < n; ++i) {
                id t = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(targetTensors, sObjAtIdx, i);
                if (t) roots.push_back(t);
            }
        }

        std::unordered_set<uintptr_t> visited;
        std::vector<id> postorder;
        SEL sOp = sel_registerName("operation");
        SEL sInTensors = sel_registerName("inputTensors");
        SEL sOutTensors = sel_registerName("outputTensors");
        SEL sName = sel_registerName("name");

        auto dfs = [&](auto & self_dfs, id op) -> void {
            if (!op || visited.size() >= 8192u) return;
            const uintptr_t okey = (uintptr_t)(__bridge void *)op;
            if (!visited.insert(okey).second) return;
            if ([op respondsToSelector:sInTensors]) {
                id ins = ((id(*)(id, SEL))objc_msgSend)(op, sInTensors);
                if (ins && [ins respondsToSelector:sCount]) {
                    const NSUInteger ni = ((NSUInteger(*)(id, SEL))objc_msgSend)(ins, sCount);
                    for (NSUInteger i = 0; i < ni; ++i) {
                        id tin = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(ins, sObjAtIdx, i);
                        if (tin && [tin respondsToSelector:sOp]) {
                            id pop = ((id(*)(id, SEL))objc_msgSend)(tin, sOp);
                            if (pop) self_dfs(self_dfs, pop);
                        }
                    }
                }
            }
            postorder.push_back(op);
        };

        for (id rt : roots) {
            if ([rt respondsToSelector:sOp]) {
                id op = ((id(*)(id, SEL))objc_msgSend)(rt, sOp);
                if (op) dfs(dfs, op);
            }
        }

        std::map<std::string, uint64_t> op_hist;
        std::map<std::string, uint64_t> const_dtype_bytes;
        std::map<std::string, uint64_t> conv_sig_counts;
        uint64_t const_ops = 0;
        uint64_t const_bytes = 0;
        std::vector<std::string> non_const_lines;

        for (id op : postorder) {
            const char *cls_c = object_getClassName(op);
            std::string cls = cls_c ? cls_c : "UnknownOp";
            op_hist[cls]++;
            const bool is_const = (cls.find("Constant") != std::string::npos);

            id ins = [op respondsToSelector:sInTensors] ? ((id(*)(id, SEL))objc_msgSend)(op, sInTensors) : nil;
            id outs = [op respondsToSelector:sOutTensors] ? ((id(*)(id, SEL))objc_msgSend)(op, sOutTensors) : nil;

            if (is_const) {
                const_ops++;
                if (outs && [outs respondsToSelector:sCount]) {
                    const NSUInteger no = ((NSUInteger(*)(id, SEL))objc_msgSend)(outs, sCount);
                    for (NSUInteger i = 0; i < no; ++i) {
                        id to = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(outs, sObjAtIdx, i);
                        uint64_t elms = 0;
                        uint32_t dt = 0;
                        (void)mps_tensor_desc(to, &elms, &dt);
                        uint32_t eb = 4;
                        std::string dname = mps_dtype_name(dt, &eb);
                        uint64_t b = elms * (uint64_t)eb;
                        const_bytes += b;
                        const_dtype_bytes[dname] += b;
                    }
                }
                continue;
            }

            std::string in_s, out_s;
            std::vector<std::string> in_descs, out_descs;
            if (ins && [ins respondsToSelector:sCount]) {
                const NSUInteger ni = ((NSUInteger(*)(id, SEL))objc_msgSend)(ins, sCount);
                for (NSUInteger i = 0; i < ni; ++i) {
                    if (i) in_s += ", ";
                    id ti = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(ins, sObjAtIdx, i);
                    std::string d = mps_tensor_desc(ti);
                    in_descs.push_back(d);
                    in_s += d;
                }
            }
            if (outs && [outs respondsToSelector:sCount]) {
                const NSUInteger no = ((NSUInteger(*)(id, SEL))objc_msgSend)(outs, sCount);
                for (NSUInteger i = 0; i < no; ++i) {
                    if (i) out_s += ", ";
                    id to = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(outs, sObjAtIdx, i);
                    std::string d = mps_tensor_desc(to);
                    out_descs.push_back(d);
                    out_s += d;
                }
            }
            if (cls.find("Convolution") != std::string::npos) {
                std::string sig = cls + " in=" + (in_descs.size() > 0 ? in_descs[0] : "?")
                                + " wt=" + (in_descs.size() > 1 ? in_descs[1] : "?")
                                + " out=" + (out_descs.size() > 0 ? out_descs[0] : "?");
                conv_sig_counts[sig]++;
            }
            if (non_const_lines.size() < 80u) {
                const char *nm = nullptr;
                if ([op respondsToSelector:sName]) {
                    id ns = ((id(*)(id, SEL))objc_msgSend)(op, sName);
                    if (ns && [ns respondsToSelector:sel_registerName("UTF8String")]) {
                        nm = ((const char *(*)(id, SEL))objc_msgSend)(ns, sel_registerName("UTF8String"));
                    }
                }
                char line[1024];
                snprintf(line, sizeof(line), "  [%2zu] %s | %s | (%s) -> (%s)",
                         non_const_lines.size(), cls.c_str(), nm ? nm : "", in_s.c_str(), out_s.c_str());
                non_const_lines.emplace_back(line);
            }
        }

        fprintf(stderr,
                "\n[NM-MPS-TRACE] === NEW GRAPH#%u ptr=0x%llx api=%s waitUntilCompleted=%d total_ops=%zu const_ops=%llu const_bytes=%.2f MiB rec_ops=%zu ===\n",
                rec->id, (unsigned long long)gkey, rec->api.c_str(), wait_comp,
                postorder.size(), (unsigned long long)const_ops, (double)const_bytes / (1024.0 * 1024.0),
                rec->ops.size());
        for (const auto & kv : const_dtype_bytes) {
            fprintf(stderr, "[NM-MPS-TRACE]   CONST_DTYPE %s: %.2f MiB (%llu B)\n",
                    kv.first.c_str(), (double)kv.second / (1024.0 * 1024.0), (unsigned long long)kv.second);
        }
        SEL sObjForKey = sel_registerName("objectForKey:");
        if (feeds && [feeds respondsToSelector:sAllKeys]) {
            id fkeys = ((id(*)(id, SEL))objc_msgSend)(feeds, sAllKeys);
            const NSUInteger nf = fkeys ? ((NSUInteger(*)(id, SEL))objc_msgSend)(fkeys, sCount) : 0u;
            for (NSUInteger i = 0; i < nf; ++i) {
                id ft = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(fkeys, sObjAtIdx, i);
                id fd = ((id(*)(id, SEL, id))objc_msgSend)(feeds, sObjForKey, ft);
                fprintf(stderr, "[NM-MPS-TRACE]   FEED[%lu] tensor=%s data=%s %s\n",
                        (unsigned long)i, mps_tensor_desc(ft).c_str(), mps_tensor_desc(fd).c_str(),
                        mps_tensordata_buf_desc(fd).c_str());
            }
        }
        for (size_t i = 0; i < roots.size(); ++i) {
            id rd = (resultsDict && [resultsDict respondsToSelector:sObjForKey])
                  ? ((id(*)(id, SEL, id))objc_msgSend)(resultsDict, sObjForKey, roots[i]) : nil;
            fprintf(stderr, "[NM-MPS-TRACE]   RESULT[%zu] tensor=%s %s\n",
                    i, mps_tensor_desc(roots[i]).c_str(), mps_tensordata_buf_desc(rd).c_str());
        }
        fprintf(stderr, "[NM-MPS-TRACE]   OP_HIST (%zu types):\n", op_hist.size());
        for (const auto & kv : op_hist) {
            fprintf(stderr, "[NM-MPS-TRACE]     %-44s %llu\n",
                    kv.first.c_str(), (unsigned long long)kv.second);
        }
        if (!conv_sig_counts.empty()) {
            fprintf(stderr, "[NM-MPS-TRACE]   CONV_SHAPES (%zu unique):\n", conv_sig_counts.size());
            for (const auto & kv : conv_sig_counts) {
                fprintf(stderr, "[NM-MPS-TRACE]     x%-3llu %s\n",
                        (unsigned long long)kv.second, kv.first.c_str());
            }
        }

        // Recorded builder IR summary
        std::map<std::string, uint64_t> rec_hist;
        std::vector<std::string> rec_lines;
        for (const auto & rop : rec->ops) {
            rec_hist[mps_op_kind_name(rop.kind)]++;
            if (rop.kind == MpsOpKind::ConstData || rop.kind == MpsOpKind::ConstScalar) continue;
            if (rec_lines.size() < 60u) {
                std::ostringstream oss;
                oss << "  [" << rec_lines.size() << "] " << mps_op_kind_name(rop.kind) << " out=[";
                for (size_t j = 0; j < rop.out_shape.size(); ++j) {
                    if (j) oss << ",";
                    oss << rop.out_shape[j];
                }
                oss << "]@" << mps_dtype_name(rop.out_dtype);
                if (rop.kind == MpsOpKind::Conv2D || rop.kind == MpsOpKind::DWConv2D) {
                    oss << " s=(" << rop.sx << "," << rop.sy << ") d=(" << rop.dx << "," << rop.dy
                        << ") g=" << rop.groups << " pad=(" << rop.pL << "," << rop.pR << "," << rop.pT << "," << rop.pB
                        << ") style=" << rop.padStyle << " dl=" << rop.dataLayout << " wl=" << rop.weightsLayout;
                } else if (rop.kind == MpsOpKind::AvgPool2D || rop.kind == MpsOpKind::MaxPool2D) {
                    oss << " k=(" << rop.kW << "," << rop.kH << ") s=(" << rop.sx << "," << rop.sy
                        << ") pad=(" << rop.pL << "," << rop.pR << "," << rop.pT << "," << rop.pB
                        << ") style=" << rop.padStyle << " dl=" << rop.dataLayout;
                } else if (rop.kind == MpsOpKind::Pad) {
                    oss << " mode=" << rop.padMode << " L=[" << rop.leftPad[0] << "," << rop.leftPad[1] << "," << rop.leftPad[2] << "," << rop.leftPad[3]
                        << "] R=[" << rop.rightPad[0] << "," << rop.rightPad[1] << "," << rop.rightPad[2] << "," << rop.rightPad[3]
                        << "] val=" << rop.padConstVal;
                } else if (rop.kind == MpsOpKind::Resize) {
                    oss << " sz=(" << rop.resizeH << "," << rop.resizeW << ") mode=" << rop.resizeMode
                        << " center=" << (rop.centerResult ? 1 : 0) << " align=" << (rop.alignCorners ? 1 : 0)
                        << " dl=" << rop.dataLayout;
                } else if (rop.kind == MpsOpKind::DepthToSpace2D) {
                    oss << " axes=(" << rop.wAxis << "," << rop.hAxis << "," << rop.dAxis << ") blk=" << rop.blockSize
                        << " ps=" << (rop.usePixelShuffle ? 1 : 0);
                } else if (rop.kind == MpsOpKind::Concat || rop.kind == MpsOpKind::SoftMax) {
                    oss << " axis=" << rop.axis;
                } else if (rop.kind == MpsOpKind::Slice) {
                    oss << " dim=" << rop.axis << " start=" << rop.sliceStart << " len=" << rop.sliceLen;
                } else if (rop.kind == MpsOpKind::Clamp && rop.in_tensors.size() >= 3u) {
                    auto itMin = rec->consts.find(rop.in_tensors[1]);
                    auto itMax = rec->consts.find(rop.in_tensors[2]);
                    if (itMin != rec->consts.end() && itMin->second.is_scalar) oss << " min=" << itMin->second.scalar_val;
                    if (itMax != rec->consts.end() && itMax->second.is_scalar) oss << " max=" << itMax->second.scalar_val;
                }
                rec_lines.push_back(oss.str());
            }
        }
        if (!rec_hist.empty()) {
            fprintf(stderr, "[NM-MPS-TRACE]   REC_OP_HIST (%zu types):\n", rec_hist.size());
            for (const auto & kv : rec_hist) {
                fprintf(stderr, "[NM-MPS-TRACE]     %-24s %llu\n",
                        kv.first.c_str(), (unsigned long long)kv.second);
            }
            fprintf(stderr, "[NM-MPS-TRACE]   REC_OPS (first %zu):\n", rec_lines.size());
            for (const auto & l : rec_lines) {
                fprintf(stderr, "[NM-MPS-TRACE] %s\n", l.c_str());
            }
        }

        fprintf(stderr, "[NM-MPS-TRACE]   NON_CONST_OPS (first %zu):\n", non_const_lines.size());
        for (const auto & l : non_const_lines) {
            fprintf(stderr, "[NM-MPS-TRACE] %s\n", l.c_str());
        }
    }

    if (rec->calls == 1u || rec->calls == 5u || (rec->calls % 20u) == 0u) {
        const double avg = rec->sum_ms / (double)rec->calls;
        fprintf(stderr,
                "[NM-MPS-TRACE] STATS GRAPH#%u api=%s calls=%llu sum_ms=%.2f avg_ms=%.3f min_ms=%.3f max_ms=%.3f\n",
                rec->id, rec->api.c_str(), (unsigned long long)rec->calls,
                rec->sum_ms, avg, rec->min_ms, rec->max_ms);
    }
    fflush(stderr);
}

// Helper invoked only when commandBuffer has zero prior GPU work recorded (caller can provide callback)
using CmdBufCleanFn = bool (*)(id cmdBuf);
static CmdBufCleanFn gCmdBufCleanFn = nullptr;

static bool try_npu_matmul(id self, id cmdBuf, id leftMat, id rightMat, id resultMat) {
    if (!offload_enabled()) return false;
    NpuOffloadCtx & statCtx = NpuOffloadCtx::instance();
    if (gCmdBufCleanFn && !gCmdBufCleanFn(cmdBuf)) {
        statCtx.fb_dirty_cb.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const NSUInteger M = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("M"));
    const NSUInteger N = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("N"));
    const NSUInteger K = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("K"));
    const NSUInteger batch = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("batchSize"));
    const double alpha = ((double(*)(id, SEL))objc_msgSend)(self, sel_registerName("alpha"));
    const double beta = ((double(*)(id, SEL))objc_msgSend)(self, sel_registerName("beta"));
    const BOOL transA = ((BOOL(*)(id, SEL))objc_msgSend)(self, sel_registerName("transA"));
    const BOOL transB = ((BOOL(*)(id, SEL))objc_msgSend)(self, sel_registerName("transB"));

    if (batch > 1 || transA || alpha != 1.0 || beta != 0.0) {
        statCtx.fb_param.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    // Cost gate: offload medium/large GEMM where RPC setup is amortized (>= 64M MACs)
    const uint64_t macs = (uint64_t)M * (uint64_t)N * (uint64_t)K;
    if (M < 128 || N < 128 || K < 128 || macs < (64ULL << 20)) {
        statCtx.fb_shape.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    id<MTLBuffer> bufA = ((id<MTLBuffer>(*)(id, SEL))objc_msgSend)(leftMat, sel_registerName("data"));
    id<MTLBuffer> bufB = ((id<MTLBuffer>(*)(id, SEL))objc_msgSend)(rightMat, sel_registerName("data"));
    id<MTLBuffer> bufC = ((id<MTLBuffer>(*)(id, SEL))objc_msgSend)(resultMat, sel_registerName("data"));
    if (!bufA || !bufB || !bufC ||
        bufA.storageMode == MTLStorageModePrivate ||
        bufB.storageMode == MTLStorageModePrivate ||
        bufC.storageMode == MTLStorageModePrivate) {
        statCtx.fb_storage.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const uint32_t dtA = ((uint32_t(*)(id, SEL))objc_msgSend)(leftMat, sel_registerName("dataType"));
    const uint32_t dtB = ((uint32_t(*)(id, SEL))objc_msgSend)(rightMat, sel_registerName("dataType"));
    const uint32_t dtC = ((uint32_t(*)(id, SEL))objc_msgSend)(resultMat, sel_registerName("dataType"));
    // MPSDataTypeFloat16 = 0x10000010
    if (dtA != 0x10000010u || dtB != 0x10000010u || dtC != 0x10000010u) {
        statCtx.fb_dtype.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const NSUInteger offA = ((NSUInteger(*)(id, SEL))objc_msgSend)(leftMat, sel_registerName("offset"));
    const NSUInteger offB = ((NSUInteger(*)(id, SEL))objc_msgSend)(rightMat, sel_registerName("offset"));
    const NSUInteger offC = ((NSUInteger(*)(id, SEL))objc_msgSend)(resultMat, sel_registerName("offset"));
    const NSUInteger rbA = ((NSUInteger(*)(id, SEL))objc_msgSend)(leftMat, sel_registerName("rowBytes"));
    const NSUInteger rbB = ((NSUInteger(*)(id, SEL))objc_msgSend)(rightMat, sel_registerName("rowBytes"));
    const NSUInteger rbC = ((NSUInteger(*)(id, SEL))objc_msgSend)(resultMat, sel_registerName("rowBytes"));
    const NSUInteger bCols = transB ? K : N;
    const NSUInteger bRows = transB ? N : K;
    if (rbA != K * 2u || rbB != bCols * 2u || rbC != N * 2u) {
        statCtx.fb_layout.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const void *pA = (const uint8_t *)bufA.contents + offA;
    const void *pB = (const uint8_t *)bufB.contents + offB;
    void *pC = (uint8_t *)bufC.contents + offC;
    if (!pA || !pB || !pC) {
        statCtx.fb_storage.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    std::lock_guard<std::mutex> lk(statCtx.mu);
    if (!statCtx.ensure_ready_locked()) {
        statCtx.fb_rpc.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const size_t aBytes = (size_t)M * K * 2u;
    const size_t bBytes = (size_t)bRows * bCols * 2u;
    const size_t cBytes = (size_t)M * N * 2u;
    if (!statCtx.ensure_scratch(statCtx.scratch_a, aBytes) ||
        !statCtx.ensure_scratch(statCtx.scratch_b, bBytes) ||
        !statCtx.ensure_scratch(statCtx.scratch_c, cBytes)) {
        statCtx.fb_rpc.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    memcpy(statCtx.scratch_a.cpu_ptr, pA, aBytes);
    memcpy(statCtx.scratch_b.cpu_ptr, pB, bBytes);

    uint32_t prm[4] = { (uint32_t)M, (uint32_t)N, (uint32_t)K, transB ? 1u : 0u };
    x1e_npu_arg_t args[4] = {
        { prm, sizeof(prm), 0u, 0u },
        { nullptr, aBytes, statCtx.scratch_a.buf_id, 0u },
        { nullptr, bBytes, statCtx.scratch_b.buf_id, 0u },
        { nullptr, cBytes, statCtx.scratch_c.buf_id, 0u },
    };
    const uint32_t sc = X1E_NPU_SKEL_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u);
    if (statCtx.api.invoke(statCtx.sess, statCtx.skel, sc, args, 10000u) != 0) {
        statCtx.fb_rpc.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    memcpy(pC, statCtx.scratch_c.cpu_ptr, cBytes);
    statCtx.matmul_hits.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

static void x1e_mps_matmul_encode(id self, SEL _cmd, id cmdBuf, id leftMat, id rightMat, id resultMat) {
    if (trace_graph_enabled()) {
        const NSUInteger M = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("M"));
        const NSUInteger N = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("N"));
        const NSUInteger K = ((NSUInteger(*)(id, SEL))objc_msgSend)(self, sel_registerName("K"));
        const BOOL tA = ((BOOL(*)(id, SEL))objc_msgSend)(self, sel_registerName("transA"));
        const BOOL tB = ((BOOL(*)(id, SEL))objc_msgSend)(self, sel_registerName("transB"));
        const uint32_t dt = leftMat ? ((uint32_t(*)(id, SEL))objc_msgSend)(leftMat, sel_registerName("dataType")) : 0u;
        char kbuf[128];
        snprintf(kbuf, sizeof(kbuf), "M=%lu,N=%lu,K=%lu,dt=%s,tA=%d,tB=%d",
                 (unsigned long)M, (unsigned long)N, (unsigned long)K, mps_dtype_name(dt).c_str(), tA ? 1 : 0, tB ? 1 : 0);
        NpuOffloadCtx & ctx = NpuOffloadCtx::instance();
        std::lock_guard<std::mutex> lk(ctx.trace_mu);
        ctx.matmul_traces[kbuf]++;
    }
    if (try_npu_matmul(self, cmdBuf, leftMat, rightMat, resultMat)) {
        return;
    }
    if (offload_enabled()) {
        NpuOffloadCtx::instance().matmul_fallbacks.fetch_add(1u, std::memory_order_relaxed);
    }
    if (orig_mps_matmul_encode) {
        orig_mps_matmul_encode(self, _cmd, cmdBuf, leftMat, rightMat, resultMat);
    }
}

static bool try_npu_nd_matmul(id self, id cmdBuf, NSArray *srcs, id dstArr) {
    static Class sNdMmCls = objc_getClass("MPSNDArrayMatrixMultiplication");
    if (!offload_enabled() || !sNdMmCls || ![self isKindOfClass:sNdMmCls]) return false;
    NpuOffloadCtx & statCtx = NpuOffloadCtx::instance();
    if (gCmdBufCleanFn && !gCmdBufCleanFn(cmdBuf)) {
        statCtx.fb_dirty_cb.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    if (!srcs || srcs.count < 2 || !dstArr) {
        statCtx.fb_param.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    const double alpha = ((double(*)(id, SEL))objc_msgSend)(self, sel_registerName("alpha"));
    const double beta  = ((double(*)(id, SEL))objc_msgSend)(self, sel_registerName("beta"));
    if (alpha != 1.0 || (srcs.count >= 3 && beta != 0.0)) {
        statCtx.fb_param.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    id aArr = srcs[0], bArr = srcs[1];
    const NSUInteger ndA = ((NSUInteger(*)(id, SEL))objc_msgSend)(aArr, sel_registerName("numberOfDimensions"));
    const NSUInteger ndB = ((NSUInteger(*)(id, SEL))objc_msgSend)(bArr, sel_registerName("numberOfDimensions"));
    const NSUInteger ndC = ((NSUInteger(*)(id, SEL))objc_msgSend)(dstArr, sel_registerName("numberOfDimensions"));
    if (ndA != 2 || ndB != 2 || ndC != 2) {
        statCtx.fb_layout.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const uint32_t dtA = ((uint32_t(*)(id, SEL))objc_msgSend)(aArr, sel_registerName("dataType"));
    const uint32_t dtB = ((uint32_t(*)(id, SEL))objc_msgSend)(bArr, sel_registerName("dataType"));
    const uint32_t dtC = ((uint32_t(*)(id, SEL))objc_msgSend)(dstArr, sel_registerName("dataType"));
    if (dtA != 0x10000010u || dtB != 0x10000010u || dtC != 0x10000010u) {
        statCtx.fb_dtype.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const NSUInteger K = ((NSUInteger(*)(id, SEL, NSUInteger))objc_msgSend)(aArr, sel_registerName("lengthOfDimension:"), 0);
    const NSUInteger M = ((NSUInteger(*)(id, SEL, NSUInteger))objc_msgSend)(aArr, sel_registerName("lengthOfDimension:"), 1);
    const NSUInteger N = ((NSUInteger(*)(id, SEL, NSUInteger))objc_msgSend)(bArr, sel_registerName("lengthOfDimension:"), 0);
    const NSUInteger Kb = ((NSUInteger(*)(id, SEL, NSUInteger))objc_msgSend)(bArr, sel_registerName("lengthOfDimension:"), 1);
    if (Kb != K || M < 128 || N < 128 || K < 128 || ((uint64_t)M * N * K) < (64ULL << 20)) {
        statCtx.fb_shape.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    std::lock_guard<std::mutex> lk(statCtx.mu);
    if (!statCtx.ensure_ready_locked()) {
        statCtx.fb_rpc.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    const size_t aBytes = (size_t)M * K * 2u;
    const size_t bBytes = (size_t)K * N * 2u;
    const size_t cBytes = (size_t)M * N * 2u;
    if (!statCtx.ensure_scratch(statCtx.scratch_a, aBytes) ||
        !statCtx.ensure_scratch(statCtx.scratch_b, bBytes) ||
        !statCtx.ensure_scratch(statCtx.scratch_c, cBytes)) {
        statCtx.fb_rpc.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    ((void(*)(id, SEL, void *, NSInteger *))objc_msgSend)(aArr, sel_registerName("readBytes:strideBytes:"), statCtx.scratch_a.cpu_ptr, nullptr);
    ((void(*)(id, SEL, void *, NSInteger *))objc_msgSend)(bArr, sel_registerName("readBytes:strideBytes:"), statCtx.scratch_b.cpu_ptr, nullptr);
    uint32_t prm[4] = { (uint32_t)M, (uint32_t)N, (uint32_t)K, 0u };
    x1e_npu_arg_t args[4] = {
        { prm, sizeof(prm), 0u, 0u },
        { nullptr, aBytes, statCtx.scratch_a.buf_id, 0u },
        { nullptr, bBytes, statCtx.scratch_b.buf_id, 0u },
        { nullptr, cBytes, statCtx.scratch_c.buf_id, 0u },
    };
    const uint32_t sc = X1E_NPU_SKEL_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u);
    if (statCtx.api.invoke(statCtx.sess, statCtx.skel, sc, args, 10000u) != 0) {
        statCtx.fb_rpc.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    ((void(*)(id, SEL, const void *, NSInteger *))objc_msgSend)(dstArr, sel_registerName("writeBytes:strideBytes:"), statCtx.scratch_c.cpu_ptr, nullptr);
    statCtx.matmul_hits.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

static void x1e_mps_nd_matmul_encode(id self, SEL _cmd, id cmdBuf, id srcs, id dstArr) {
    if (try_npu_nd_matmul(self, cmdBuf, srcs, dstArr)) {
        return;
    }
    if (offload_enabled()) {
        static Class sNdMmCls = objc_getClass("MPSNDArrayMatrixMultiplication");
        if (sNdMmCls && [self isKindOfClass:sNdMmCls]) {
            NpuOffloadCtx::instance().matmul_fallbacks.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    if (orig_mps_nd_matmul_encode) {
        orig_mps_nd_matmul_encode(self, _cmd, cmdBuf, srcs, dstArr);
    }
}

#include "X1EMpsGraphNpuCompiler.hpp"

// A synchronous MPSGraph run can forward to another run selector while the
// verification path owns rec->mu. Only the outer call performs routing/tracing.
static thread_local unsigned x1e_mps_run_depth = 0;
struct MpsRunScope {
    bool top = x1e_mps_run_depth++ == 0;
    ~MpsRunScope() { --x1e_mps_run_depth; }
};

static void x1e_mps_graph_run(id self, SEL _cmd, id queue, id feeds, id targetOps, id resultsDict) {
    MpsRunScope runScope;
    if (!runScope.top) { orig_mps_graph_run(self, _cmd, queue, feeds, targetOps, resultsDict); return; }
    if (offload_enabled()) {
        NpuOffloadCtx::instance().mpsgraph_seen.fetch_add(1u, std::memory_order_relaxed);
        auto origCall = [&]() {
            if (orig_mps_graph_run) orig_mps_graph_run(self, _cmd, queue, feeds, targetOps, resultsDict);
        };
        if (try_run_mpsgraph_npu(self, queue, feeds, targetOps, resultsDict, nil, origCall)) {
            return;
        }
    }
    if (trace_graph_enabled()) {
        const double t0 = monotonic_ms_now();
        if (orig_mps_graph_run) orig_mps_graph_run(self, _cmd, queue, feeds, targetOps, resultsDict);
        const double dt = monotonic_ms_now() - t0;
        trace_mpsgraph_dump_and_record(self, "run", feeds, nil, resultsDict, nil, dt);
        return;
    }
    if (orig_mps_graph_run) {
        orig_mps_graph_run(self, _cmd, queue, feeds, targetOps, resultsDict);
    }
}

static id x1e_mps_graph_run_tensors(id self, SEL _cmd, id queue, id feeds, id targetTensors, id targetOps) {
    MpsRunScope runScope;
    if (!runScope.top) return orig_mps_graph_run_tensors(self, _cmd, queue, feeds, targetTensors, targetOps);
    if (offload_enabled()) {
        NpuOffloadCtx::instance().mpsgraph_seen.fetch_add(1u, std::memory_order_relaxed);
    }
    if (trace_graph_enabled()) {
        const double t0 = monotonic_ms_now();
        id res = orig_mps_graph_run_tensors ? orig_mps_graph_run_tensors(self, _cmd, queue, feeds, targetTensors, targetOps) : nil;
        const double dt = monotonic_ms_now() - t0;
        trace_mpsgraph_dump_and_record(self, "run_tensors", feeds, targetTensors, res, nil, dt);
        return res;
    }
    return orig_mps_graph_run_tensors ? orig_mps_graph_run_tensors(self, _cmd, queue, feeds, targetTensors, targetOps) : nil;
}

static void x1e_mps_graph_run_async(id self, SEL _cmd, id queue, id feeds, id targetOps, id resultsDict, id execDesc) {
    MpsRunScope runScope;
    if (!runScope.top) { orig_mps_graph_run_async(self, _cmd, queue, feeds, targetOps, resultsDict, execDesc); return; }
    if (offload_enabled()) {
        NpuOffloadCtx::instance().mpsgraph_seen.fetch_add(1u, std::memory_order_relaxed);
        auto origCall = [&]() {
            if (orig_mps_graph_run_async) orig_mps_graph_run_async(self, _cmd, queue, feeds, targetOps, resultsDict, execDesc);
        };
        if (try_run_mpsgraph_npu(self, queue, feeds, targetOps, resultsDict, execDesc, origCall)) {
            return;
        }
    }
    if (trace_graph_enabled()) {
        const double t0 = monotonic_ms_now();
        if (orig_mps_graph_run_async) orig_mps_graph_run_async(self, _cmd, queue, feeds, targetOps, resultsDict, execDesc);
        const double dt = monotonic_ms_now() - t0;
        trace_mpsgraph_dump_and_record(self, "runAsync", feeds, nil, resultsDict, execDesc, dt);
        return;
    }
    if (orig_mps_graph_run_async) {
        orig_mps_graph_run_async(self, _cmd, queue, feeds, targetOps, resultsDict, execDesc);
    }
}

static id x1e_mps_graph_run_async_tensors(id self, SEL _cmd, id queue, id feeds, id targetTensors, id targetOps, id execDesc) {
    MpsRunScope runScope;
    if (!runScope.top) return orig_mps_graph_run_async_tensors(self, _cmd, queue, feeds, targetTensors, targetOps, execDesc);
    if (offload_enabled()) {
        NpuOffloadCtx::instance().mpsgraph_seen.fetch_add(1u, std::memory_order_relaxed);
    }
    if (trace_graph_enabled()) {
        const double t0 = monotonic_ms_now();
        id res = orig_mps_graph_run_async_tensors ? orig_mps_graph_run_async_tensors(self, _cmd, queue, feeds, targetTensors, targetOps, execDesc) : nil;
        const double dt = monotonic_ms_now() - t0;
        trace_mpsgraph_dump_and_record(self, "runAsync_tensors", feeds, targetTensors, res, execDesc, dt);
        return res;
    }
    return orig_mps_graph_run_async_tensors ? orig_mps_graph_run_async_tensors(self, _cmd, queue, feeds, targetTensors, targetOps, execDesc) : nil;
}

static id (*orig_b_placeholder)(id, SEL, id, id) = nullptr;
static id (*orig_b_placeholder_typed)(id, SEL, id, uint32_t, id) = nullptr;
static id (*orig_b_const_data)(id, SEL, id, id, uint32_t) = nullptr;
static id (*orig_b_const_scalar)(id, SEL, double, uint32_t) = nullptr;
static id (*orig_b_conv2d)(id, SEL, id, id, id, id) = nullptr;
static id (*orig_b_dwconv2d)(id, SEL, id, id, id, id) = nullptr;
static id (*orig_b_add)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_sub)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_mul)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_div)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_relu)(id, SEL, id, id) = nullptr;
static id (*orig_b_tanh)(id, SEL, id, id) = nullptr;
static id (*orig_b_clamp)(id, SEL, id, id, id, id) = nullptr;
static id (*orig_b_min)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_lessthan)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_select)(id, SEL, id, id, id, id) = nullptr;
static id (*orig_b_norm)(id, SEL, id, id, id, id, id, float, id) = nullptr;
static id (*orig_b_avgpool)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_maxpool)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_pad)(id, SEL, id, NSInteger, id, id, double, id) = nullptr;
static id (*orig_b_concat)(id, SEL, id, NSInteger, id) = nullptr;
static id (*orig_b_slice)(id, SEL, id, NSUInteger, NSInteger, NSInteger, id) = nullptr;
static id (*orig_b_reshape)(id, SEL, id, id, id) = nullptr;
static id (*orig_b_resize)(id, SEL, id, id, NSUInteger, BOOL, BOOL, NSUInteger, id) = nullptr;
static id (*orig_b_d2s)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger, NSUInteger, BOOL, id) = nullptr;
static id (*orig_b_softmax)(id, SEL, id, NSInteger, id) = nullptr;

static inline void rec_fill_out_tensor(RecordedOp & rop, id outT) {
    rop.out_tensor = (uintptr_t)(__bridge void *)outT;
    if (!outT) return;
    SEL sShape = sel_registerName("shape");
    SEL sDt = sel_registerName("dataType");
    if ([outT respondsToSelector:sShape]) {
        rop.out_shape = mps_shape_vec(((id(*)(id, SEL))objc_msgSend)(outT, sShape));
    }
    if ([outT respondsToSelector:sDt]) {
        rop.out_dtype = ((uint32_t(*)(id, SEL))objc_msgSend)(outT, sDt);
    }
}

static inline void rec_push_op(id graph, RecordedOp && rop) {
    auto rec = get_or_create_graph_rec(graph);
    if (!rec) return;
    std::lock_guard<std::mutex> lk(rec->mu);
    rec->ops.push_back(std::move(rop));
}

static thread_local int g_mps_builder_depth = 0;
struct MpsBuilderScope {
    bool top;
    MpsBuilderScope() : top(g_mps_builder_depth++ == 0) {}
    ~MpsBuilderScope() { --g_mps_builder_depth; }
};

static id x1e_b_placeholder(id self, SEL _cmd, id shape, id name) {
    MpsBuilderScope bs;
    id out = orig_b_placeholder ? orig_b_placeholder(self, _cmd, shape, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Placeholder; rec_fill_out_tensor(rop, out);
        rec_push_op(self, std::move(rop));
    }
    return out;
}

// MPSGraph exposes both default-FP32 and explicit-datatype placeholders.
// Nested forwarding between those selectors must produce only one graph node.
static id x1e_b_placeholder_typed(id self, SEL _cmd, id shape, uint32_t dt, id name) {
    MpsBuilderScope bs;
    id out = orig_b_placeholder_typed ? orig_b_placeholder_typed(self, _cmd, shape, dt, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Placeholder; rec_fill_out_tensor(rop, out);
        rec_push_op(self, std::move(rop));
    }
    return out;
}

static id x1e_b_const_data(id self, SEL _cmd, id data, id shape, uint32_t dt) {
    MpsBuilderScope bs;
    id out = orig_b_const_data ? orig_b_const_data(self, _cmd, data, shape, dt) : nil;
    if (out && bs.top) {
        auto rec = get_or_create_graph_rec(self);
        if (rec) {
            RecordedConst rc{};
            rc.shape = mps_shape_vec(shape);
            rc.dataType = dt;
            const void *p = data ? ((const void *(*)(id, SEL))objc_msgSend)(data, sel_registerName("bytes")) : nullptr;
            const NSUInteger len = data ? ((NSUInteger(*)(id, SEL))objc_msgSend)(data, sel_registerName("length")) : 0u;
            rc.byte_size = (uint64_t)len;
            if (p && len > 0u && (offload_enabled() || len <= 64u)) {
                rc.bytes.resize(len);
                memcpy(rc.bytes.data(), p, len);
            }
            RecordedOp rop{}; rop.kind = MpsOpKind::ConstData; rec_fill_out_tensor(rop, out);
            std::lock_guard<std::mutex> lk(rec->mu);
            rec->consts[(uintptr_t)(__bridge void *)out] = std::move(rc);
            rec->ops.push_back(std::move(rop));
        }
    }
    return out;
}

static id x1e_b_const_scalar(id self, SEL _cmd, double scalar, uint32_t dt) {
    MpsBuilderScope bs;
    id out = orig_b_const_scalar ? orig_b_const_scalar(self, _cmd, scalar, dt) : nil;
    if (out && bs.top) {
        auto rec = get_or_create_graph_rec(self);
        if (rec) {
            RecordedConst rc{};
            rc.dataType = dt;
            rc.is_scalar = true;
            rc.scalar_val = scalar;
            rc.byte_size = 4u;
            RecordedOp rop{}; rop.kind = MpsOpKind::ConstScalar; rec_fill_out_tensor(rop, out);
            std::lock_guard<std::mutex> lk(rec->mu);
            rec->consts[(uintptr_t)(__bridge void *)out] = std::move(rc);
            rec->ops.push_back(std::move(rop));
        }
    }
    return out;
}

static id x1e_b_conv_common(id self, SEL _cmd, id (*orig)(id, SEL, id, id, id, id), MpsOpKind kind, id src, id wt, id desc, id name) {
    MpsBuilderScope bs;
    id out = orig ? orig(self, _cmd, src, wt, desc, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = kind; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)src, (uintptr_t)(__bridge void *)wt };
        if (desc) {
            auto uprop = [&](const char *s, uint32_t def) -> uint32_t {
                SEL sel = sel_registerName(s);
                return [desc respondsToSelector:sel] ? (uint32_t)((NSUInteger(*)(id, SEL))objc_msgSend)(desc, sel) : def;
            };
            rop.sx = uprop("strideInX", 1u);
            rop.sy = uprop("strideInY", 1u);
            rop.dx = uprop("dilationRateInX", 1u);
            rop.dy = uprop("dilationRateInY", 1u);
            rop.groups = uprop("groups", 1u);
            rop.pL = uprop("paddingLeft", 0u);
            rop.pR = uprop("paddingRight", 0u);
            rop.pT = uprop("paddingTop", 0u);
            rop.pB = uprop("paddingBottom", 0u);
            rop.padStyle = uprop("paddingStyle", 0u);
            rop.dataLayout = uprop("dataLayout", 0u);
            rop.weightsLayout = uprop("weightsLayout", 0u);
        }
        rec_push_op(self, std::move(rop));
    }
    return out;
}

static id x1e_b_conv2d(id self, SEL _cmd, id src, id wt, id desc, id name) {
    return x1e_b_conv_common(self, _cmd, orig_b_conv2d, MpsOpKind::Conv2D, src, wt, desc, name);
}
static id x1e_b_dwconv2d(id self, SEL _cmd, id src, id wt, id desc, id name) {
    return x1e_b_conv_common(self, _cmd, orig_b_dwconv2d, MpsOpKind::DWConv2D, src, wt, desc, name);
}

static id x1e_b_bin2(id self, SEL _cmd, id (*orig)(id, SEL, id, id, id), MpsOpKind kind, id a, id b, id name) {
    MpsBuilderScope bs;
    id out = orig ? orig(self, _cmd, a, b, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = kind; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)a, (uintptr_t)(__bridge void *)b };
        rec_push_op(self, std::move(rop));
    }
    return out;
}

static id x1e_b_add(id self, SEL _cmd, id a, id b, id name) { return x1e_b_bin2(self, _cmd, orig_b_add, MpsOpKind::Add, a, b, name); }
static id x1e_b_sub(id self, SEL _cmd, id a, id b, id name) { return x1e_b_bin2(self, _cmd, orig_b_sub, MpsOpKind::Sub, a, b, name); }
static id x1e_b_mul(id self, SEL _cmd, id a, id b, id name) { return x1e_b_bin2(self, _cmd, orig_b_mul, MpsOpKind::Mul, a, b, name); }
static id x1e_b_div(id self, SEL _cmd, id a, id b, id name) { return x1e_b_bin2(self, _cmd, orig_b_div, MpsOpKind::Div, a, b, name); }
static id x1e_b_min(id self, SEL _cmd, id a, id b, id name) { return x1e_b_bin2(self, _cmd, orig_b_min, MpsOpKind::Min, a, b, name); }
static id x1e_b_lessthan(id self, SEL _cmd, id a, id b, id name) { return x1e_b_bin2(self, _cmd, orig_b_lessthan, MpsOpKind::LessThan, a, b, name); }

static id x1e_b_relu(id self, SEL _cmd, id x, id name) {
    MpsBuilderScope bs;
    id out = orig_b_relu ? orig_b_relu(self, _cmd, x, name) : nil;
    if (out && bs.top) { RecordedOp rop{}; rop.kind = MpsOpKind::ReLU; rec_fill_out_tensor(rop, out); rop.in_tensors = { (uintptr_t)(__bridge void *)x }; rec_push_op(self, std::move(rop)); }
    return out;
}
static id x1e_b_tanh(id self, SEL _cmd, id x, id name) {
    MpsBuilderScope bs;
    id out = orig_b_tanh ? orig_b_tanh(self, _cmd, x, name) : nil;
    if (out && bs.top) { RecordedOp rop{}; rop.kind = MpsOpKind::Tanh; rec_fill_out_tensor(rop, out); rop.in_tensors = { (uintptr_t)(__bridge void *)x }; rec_push_op(self, std::move(rop)); }
    return out;
}
static id x1e_b_clamp(id self, SEL _cmd, id x, id lo, id hi, id name) {
    MpsBuilderScope bs;
    id out = orig_b_clamp ? orig_b_clamp(self, _cmd, x, lo, hi, name) : nil;
    if (out && bs.top) { RecordedOp rop{}; rop.kind = MpsOpKind::Clamp; rec_fill_out_tensor(rop, out); rop.in_tensors = { (uintptr_t)(__bridge void *)x, (uintptr_t)(__bridge void *)lo, (uintptr_t)(__bridge void *)hi }; rec_push_op(self, std::move(rop)); }
    return out;
}
static id x1e_b_select(id self, SEL _cmd, id p, id t, id f, id name) {
    MpsBuilderScope bs;
    id out = orig_b_select ? orig_b_select(self, _cmd, p, t, f, name) : nil;
    if (out && bs.top) { RecordedOp rop{}; rop.kind = MpsOpKind::Select; rec_fill_out_tensor(rop, out); rop.in_tensors = { (uintptr_t)(__bridge void *)p, (uintptr_t)(__bridge void *)t, (uintptr_t)(__bridge void *)f }; rec_push_op(self, std::move(rop)); }
    return out;
}
static id x1e_b_norm(id self, SEL _cmd, id x, id mean, id var, id gamma, id beta, float eps, id name) {
    MpsBuilderScope bs;
    id out = orig_b_norm ? orig_b_norm(self, _cmd, x, mean, var, gamma, beta, eps, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::BatchNorm; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x, (uintptr_t)(__bridge void *)mean, (uintptr_t)(__bridge void *)var, (uintptr_t)(__bridge void *)gamma, (uintptr_t)(__bridge void *)beta };
        rop.epsilon = eps;
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_pool_common(id self, SEL _cmd, id (*orig)(id, SEL, id, id, id), MpsOpKind kind, id src, id desc, id name) {
    MpsBuilderScope bs;
    id out = orig ? orig(self, _cmd, src, desc, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = kind; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)src };
        if (desc) {
            auto uprop = [&](const char *s, uint32_t def) -> uint32_t {
                SEL sel = sel_registerName(s);
                return [desc respondsToSelector:sel] ? (uint32_t)((NSUInteger(*)(id, SEL))objc_msgSend)(desc, sel) : def;
            };
            rop.kW = uprop("kernelWidth", 1u);
            rop.kH = uprop("kernelHeight", 1u);
            rop.sx = uprop("strideInX", 1u);
            rop.sy = uprop("strideInY", 1u);
            rop.pL = uprop("paddingLeft", 0u);
            rop.pR = uprop("paddingRight", 0u);
            rop.pT = uprop("paddingTop", 0u);
            rop.pB = uprop("paddingBottom", 0u);
            rop.padStyle = uprop("paddingStyle", 0u);
            rop.dataLayout = uprop("dataLayout", 0u);
        }
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_avgpool(id self, SEL _cmd, id src, id desc, id name) { return x1e_b_pool_common(self, _cmd, orig_b_avgpool, MpsOpKind::AvgPool2D, src, desc, name); }
static id x1e_b_maxpool(id self, SEL _cmd, id src, id desc, id name) { return x1e_b_pool_common(self, _cmd, orig_b_maxpool, MpsOpKind::MaxPool2D, src, desc, name); }

static id x1e_b_pad(id self, SEL _cmd, id x, NSInteger mode, id lpad, id rpad, double cval, id name) {
    MpsBuilderScope bs;
    id out = orig_b_pad ? orig_b_pad(self, _cmd, x, mode, lpad, rpad, cval, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Pad; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x };
        rop.padMode = (int64_t)mode;
        rop.padConstVal = cval;
        auto lv = mps_shape_vec(lpad), rv = mps_shape_vec(rpad);
        for (size_t i = 0; i < 4u && i < lv.size(); ++i) rop.leftPad[i] = lv[i];
        for (size_t i = 0; i < 4u && i < rv.size(); ++i) rop.rightPad[i] = rv[i];
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_concat(id self, SEL _cmd, id tensors, NSInteger dim, id name) {
    MpsBuilderScope bs;
    id out = orig_b_concat ? orig_b_concat(self, _cmd, tensors, dim, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Concat; rec_fill_out_tensor(rop, out);
        rop.axis = (int64_t)dim;
        if (tensors) {
            const NSUInteger n = ((NSUInteger(*)(id, SEL))objc_msgSend)(tensors, sel_registerName("count"));
            SEL sObjAtIdx = sel_registerName("objectAtIndex:");
            for (NSUInteger i = 0; i < n; ++i) {
                id t = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(tensors, sObjAtIdx, i);
                rop.in_tensors.push_back((uintptr_t)(__bridge void *)t);
            }
        }
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_slice(id self, SEL _cmd, id x, NSUInteger dim, NSInteger start, NSInteger len, id name) {
    MpsBuilderScope bs;
    id out = orig_b_slice ? orig_b_slice(self, _cmd, x, dim, start, len, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Slice; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x };
        rop.axis = (int64_t)dim; rop.sliceStart = (int64_t)start; rop.sliceLen = (int64_t)len;
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_reshape(id self, SEL _cmd, id x, id shape, id name) {
    MpsBuilderScope bs;
    id out = orig_b_reshape ? orig_b_reshape(self, _cmd, x, shape, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Reshape; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x };
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_resize(id self, SEL _cmd, id x, id size, NSUInteger mode, BOOL center, BOOL align, NSUInteger layout, id name) {
    MpsBuilderScope bs;
    id out = orig_b_resize ? orig_b_resize(self, _cmd, x, size, mode, center, align, layout, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::Resize; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x };
        auto sv = mps_shape_vec(size);
        if (sv.size() >= 2u) { rop.resizeH = sv[0]; rop.resizeW = sv[1]; }
        rop.resizeMode = (uint32_t)mode; rop.centerResult = center != NO; rop.alignCorners = align != NO; rop.dataLayout = (uint32_t)layout;
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_d2s(id self, SEL _cmd, id x, NSUInteger wAx, NSUInteger hAx, NSUInteger dAx, NSUInteger blk, BOOL ps, id name) {
    MpsBuilderScope bs;
    id out = orig_b_d2s ? orig_b_d2s(self, _cmd, x, wAx, hAx, dAx, blk, ps, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::DepthToSpace2D; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x };
        rop.wAxis = (uint32_t)wAx; rop.hAxis = (uint32_t)hAx; rop.dAxis = (uint32_t)dAx; rop.blockSize = (uint32_t)blk; rop.usePixelShuffle = ps != NO;
        rec_push_op(self, std::move(rop));
    }
    return out;
}
static id x1e_b_softmax(id self, SEL _cmd, id x, NSInteger axis, id name) {
    MpsBuilderScope bs;
    id out = orig_b_softmax ? orig_b_softmax(self, _cmd, x, axis, name) : nil;
    if (out && bs.top) {
        RecordedOp rop{}; rop.kind = MpsOpKind::SoftMax; rec_fill_out_tensor(rop, out);
        rop.in_tensors = { (uintptr_t)(__bridge void *)x };
        rop.axis = (int64_t)axis;
        rec_push_op(self, std::move(rop));
    }
    return out;
}

static inline void x1e_npu_offload_install_once(CmdBufCleanFn cleanFn) {
    if (!offload_enabled() && !trace_graph_enabled()) return;
    static std::once_flag sOnce;
    std::call_once(sOnce, [cleanFn]() {
        gCmdBufCleanFn = cleanFn;
        dlopen("/System/Library/Frameworks/MetalPerformanceShaders.framework/MetalPerformanceShaders", RTLD_LAZY);
        dlopen("/System/Library/Frameworks/MetalPerformanceShadersGraph.framework/MetalPerformanceShadersGraph", RTLD_LAZY);
        if (Class mm = objc_getClass("MPSMatrixMultiplication")) {
            Method m = class_getInstanceMethod(mm, sel_registerName("encodeToCommandBuffer:leftMatrix:rightMatrix:resultMatrix:"));
            if (m) orig_mps_matmul_encode = (decltype(orig_mps_matmul_encode))method_setImplementation(m, (IMP)x1e_mps_matmul_encode);
        }
        if (Class ndm = objc_getClass("MPSNDArrayMatrixMultiplication")) {
            Method m = class_getInstanceMethod(ndm, sel_registerName("encodeToCommandBuffer:sourceArrays:destinationArray:"));
            if (m) orig_mps_nd_matmul_encode = (decltype(orig_mps_nd_matmul_encode))method_setImplementation(m, (IMP)x1e_mps_nd_matmul_encode);
        }
        if (Class td = objc_getClass("MPSGraphTensorData")) {
            auto hook_init = [&](const char *origName, const char *hookName) {
                SEL oSel = sel_registerName(origName);
                SEL hSel = sel_registerName(hookName);
                Method oM = class_getInstanceMethod(td, oSel);
                IMP hImp = class_getMethodImplementation([X1EMpsGraphRecBox class], hSel);
                if (oM && hImp) {
                    class_addMethod(td, hSel, hImp, method_getTypeEncoding(oM));
                    Method hM = class_getInstanceMethod(td, hSel);
                    if (hM) method_exchangeImplementations(oM, hM);
                }
            };
            hook_init("initWithMTLBuffer:shape:dataType:", "initX1eWithMTLBuffer:shape:dataType:");
            hook_init("initWithMTLBuffer:shape:dataType:rowBytes:", "initX1eWithMTLBuffer:shape:dataType:rowBytes:");
        }
        if (Class mg = objc_getClass("MPSGraph")) {
            auto swz = [&](const char *selName, auto & origPtr, IMP hookImp) {
                Method m = class_getInstanceMethod(mg, sel_registerName(selName));
                if (m) origPtr = (std::remove_reference_t<decltype(origPtr)>)method_setImplementation(m, hookImp);
            };
            swz("runWithMTLCommandQueue:feeds:targetOperations:resultsDictionary:", orig_mps_graph_run, (IMP)x1e_mps_graph_run);
            swz("runWithMTLCommandQueue:feeds:targetTensors:targetOperations:", orig_mps_graph_run_tensors, (IMP)x1e_mps_graph_run_tensors);
            swz("runAsyncWithMTLCommandQueue:feeds:targetOperations:resultsDictionary:executionDescriptor:", orig_mps_graph_run_async, (IMP)x1e_mps_graph_run_async);
            swz("runAsyncWithMTLCommandQueue:feeds:targetTensors:targetOperations:executionDescriptor:", orig_mps_graph_run_async_tensors, (IMP)x1e_mps_graph_run_async_tensors);

            swz("placeholderWithShape:name:", orig_b_placeholder, (IMP)x1e_b_placeholder);
            swz("placeholderWithShape:dataType:name:", orig_b_placeholder_typed, (IMP)x1e_b_placeholder_typed);
            swz("constantWithData:shape:dataType:", orig_b_const_data, (IMP)x1e_b_const_data);
            swz("constantWithScalar:dataType:", orig_b_const_scalar, (IMP)x1e_b_const_scalar);
            swz("convolution2DWithSourceTensor:weightsTensor:descriptor:name:", orig_b_conv2d, (IMP)x1e_b_conv2d);
            swz("depthwiseConvolution2DWithSourceTensor:weightsTensor:descriptor:name:", orig_b_dwconv2d, (IMP)x1e_b_dwconv2d);
            swz("additionWithPrimaryTensor:secondaryTensor:name:", orig_b_add, (IMP)x1e_b_add);
            swz("subtractionWithPrimaryTensor:secondaryTensor:name:", orig_b_sub, (IMP)x1e_b_sub);
            swz("multiplicationWithPrimaryTensor:secondaryTensor:name:", orig_b_mul, (IMP)x1e_b_mul);
            swz("divisionWithPrimaryTensor:secondaryTensor:name:", orig_b_div, (IMP)x1e_b_div);
            swz("reLUWithTensor:name:", orig_b_relu, (IMP)x1e_b_relu);
            swz("tanhWithTensor:name:", orig_b_tanh, (IMP)x1e_b_tanh);
            swz("clampWithTensor:minValueTensor:maxValueTensor:name:", orig_b_clamp, (IMP)x1e_b_clamp);
            swz("minimumWithPrimaryTensor:secondaryTensor:name:", orig_b_min, (IMP)x1e_b_min);
            swz("lessThanWithPrimaryTensor:secondaryTensor:name:", orig_b_lessthan, (IMP)x1e_b_lessthan);
            swz("selectWithPredicateTensor:truePredicateTensor:falsePredicateTensor:name:", orig_b_select, (IMP)x1e_b_select);
            swz("normalizationWithTensor:meanTensor:varianceTensor:gammaTensor:betaTensor:epsilon:name:", orig_b_norm, (IMP)x1e_b_norm);
            swz("avgPooling2DWithSourceTensor:descriptor:name:", orig_b_avgpool, (IMP)x1e_b_avgpool);
            swz("maxPooling2DWithSourceTensor:descriptor:name:", orig_b_maxpool, (IMP)x1e_b_maxpool);
            swz("padTensor:withPaddingMode:leftPadding:rightPadding:constantValue:name:", orig_b_pad, (IMP)x1e_b_pad);
            swz("concatTensors:dimension:name:", orig_b_concat, (IMP)x1e_b_concat);
            swz("sliceTensor:dimension:start:length:name:", orig_b_slice, (IMP)x1e_b_slice);
            swz("reshapeTensor:withShape:name:", orig_b_reshape, (IMP)x1e_b_reshape);
            swz("resizeTensor:size:mode:centerResult:alignCorners:layout:name:", orig_b_resize, (IMP)x1e_b_resize);
            swz("depthToSpace2DTensor:widthAxis:heightAxis:depthAxis:blockSize:usePixelShuffleOrder:name:", orig_b_d2s, (IMP)x1e_b_d2s);
            swz("softMaxWithTensor:axis:name:", orig_b_softmax, (IMP)x1e_b_softmax);
        }
    });
}

} // namespace x1e_metal_npu
