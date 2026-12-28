/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAneEspressoCpu.hpp: In-daemon Espresso CPU fallback backend for .espresso.net
 * models (e.g. subject_lifting, SceneNet, cr_tr_model_cj_v3).
 *
 * Runs inside x1e-aned (with +[_ANEDeviceInfo hasANE] swizzled to NO in the
 * daemon process so Espresso CPU context never recurses back into ANE XPC),
 * marshalling ANE IOSurfaces (fp16 / fp32 / BGRA8, row-stride aware) into
 * Espresso CPU buffers.
 */
#pragma once

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>

#include "X1EAneCore.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace x1e_ane {

struct EspressoNetHandle {
    void *plan = nullptr;
    uint64_t network_id = 0;
};

struct EspressoBuffer {
    void *data = nullptr;
    void *reserved = nullptr;
    size_t dim[4] = {};
    size_t stride[4] = {};
    size_t width = 0;
    size_t height = 0;
    size_t channels = 0;
    size_t batch_number = 0;
    size_t sequence_length = 0;
    size_t stride_width = 0;
    size_t stride_height = 0;
    size_t stride_channels = 0;
    size_t stride_batch_number = 0;
    size_t stride_sequence_length = 0;
    int storage_type = 0;
};
static_assert(sizeof(EspressoBuffer) == 168, "EspressoBuffer ABI size mismatch");

struct EspressoCpuApi {
    void *dl = nullptr;
    void *(*create_context)(int, int) = nullptr;
    void *(*create_plan)(void *, int) = nullptr;
    int (*plan_add_network)(void *, const char *, int, EspressoNetHandle *) = nullptr;
    int (*plan_build)(void *) = nullptr;
    int (*plan_execute_sync)(void *) = nullptr;
    int (*plan_destroy)(void *) = nullptr;
    int (*context_destroy)(void *) = nullptr;
    const char *(*get_input_blob_name)(EspressoNetHandle, uint64_t) = nullptr;
    const char *(*get_output_blob_name)(EspressoNetHandle, uint64_t) = nullptr;
    int (*declare_input)(EspressoNetHandle, const char *) = nullptr;
    int (*declare_output)(EspressoNetHandle, const char *) = nullptr;
    int (*query_blob_dimensions)(EspressoNetHandle, const char *, size_t *) = nullptr;
    int (*change_blob_shape)(EspressoNetHandle, const char *, int, int, int, int, int) = nullptr;
    int (*bind_buffer)(EspressoNetHandle, const char *, EspressoBuffer *, int, int, int) = nullptr;
    void *shared_cpu_ctx = nullptr;
    std::mutex ctx_mu;
    // Includes plans still owned by handles after a cache invalidation.
    size_t live_plans = 0;
    bool loaded = false;

    static BOOL swizzled_hasANE(id, SEL) { return NO; }

    static void ensure_daemon_no_ane_for_espresso() {
        static std::once_flag once;
        std::call_once(once, []() {
            dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_LAZY);
            Class cls = NSClassFromString(@"_ANEDeviceInfo");
            if (cls) {
                Method m = class_getClassMethod(cls, sel_registerName("hasANE"));
                if (m) method_setImplementation(m, (IMP)swizzled_hasANE);
            }
        });
    }

    bool ok_syms = false;

    bool ensure_locked() {
        if (!loaded) {
            loaded = true;
            ensure_daemon_no_ane_for_espresso();
            dl = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_LAZY | RTLD_LOCAL);
            if (!dl) return false;
            create_context = reinterpret_cast<decltype(create_context)>(dlsym(dl, "espresso_create_context"));
            create_plan = reinterpret_cast<decltype(create_plan)>(dlsym(dl, "espresso_create_plan"));
            plan_add_network = reinterpret_cast<decltype(plan_add_network)>(dlsym(dl, "espresso_plan_add_network"));
            plan_build = reinterpret_cast<decltype(plan_build)>(dlsym(dl, "espresso_plan_build"));
            plan_execute_sync = reinterpret_cast<decltype(plan_execute_sync)>(dlsym(dl, "espresso_plan_execute_sync"));
            plan_destroy = reinterpret_cast<decltype(plan_destroy)>(dlsym(dl, "espresso_plan_destroy"));
            context_destroy = reinterpret_cast<decltype(context_destroy)>(dlsym(dl, "espresso_context_destroy"));
            get_input_blob_name = reinterpret_cast<decltype(get_input_blob_name)>(dlsym(dl, "espresso_get_input_blob_name"));
            get_output_blob_name = reinterpret_cast<decltype(get_output_blob_name)>(dlsym(dl, "espresso_get_output_blob_name"));
            declare_input = reinterpret_cast<decltype(declare_input)>(dlsym(dl, "espresso_network_declare_input"));
            declare_output = reinterpret_cast<decltype(declare_output)>(dlsym(dl, "espresso_network_declare_output"));
            query_blob_dimensions = reinterpret_cast<decltype(query_blob_dimensions)>(dlsym(dl, "espresso_network_query_blob_dimensions"));
            change_blob_shape = reinterpret_cast<decltype(change_blob_shape)>(dlsym(dl, "espresso_network_change_blob_shape"));
            bind_buffer = reinterpret_cast<decltype(bind_buffer)>(dlsym(dl, "espresso_network_bind_buffer"));
            ok_syms = create_context && create_plan && plan_add_network && plan_build && plan_execute_sync &&
                      plan_destroy && context_destroy && get_input_blob_name && get_output_blob_name &&
                      declare_input && declare_output && query_blob_dimensions && change_blob_shape && bind_buffer;
        }
        if (ok_syms && !shared_cpu_ctx) {
            const char *gpu_env = getenv("X1E_ESPRESSO_GPU");
            if (gpu_env && atoi(gpu_env) > 0) {
                shared_cpu_ctx = create_context(5 /* ESPRESSO_ENGINE_METAL */, -1);
                fprintf(stderr, "[x1e-ane] X1E_ESPRESSO_GPU=1 create_context(5/METAL) -> %p\n", shared_cpu_ctx);
            }
            if (!shared_cpu_ctx) {
                shared_cpu_ctx = create_context(0 /* ESPRESSO_ENGINE_CPU */, -1);
            }
        }
        return ok_syms && shared_cpu_ctx != nullptr;
    }

    bool ensure() {
        std::lock_guard<std::mutex> lk(ctx_mu);
        return ensure_locked();
    }

    bool reclaim_idle_context() {
        std::lock_guard<std::mutex> lk(ctx_mu);
        if (!live_plans && shared_cpu_ctx && context_destroy) {
            context_destroy(shared_cpu_ctx);
            shared_cpu_ctx = nullptr;
            return true;
        }
        return false;
    }
};

static inline EspressoCpuApi &g_espresso_cpu_api() {
    static EspressoCpuApi *api = new EspressoCpuApi();
    return *api;
}

struct EspressoCpuPlan {
    static constexpr size_t kMaxShapeCache = 4u;

    struct BlobSpec {
        std::string name;
        size_t w = 0;
        size_t h = 0;
        size_t c = 0;
        size_t n = 0;
        std::unique_ptr<EspressoBuffer> bound = std::make_unique<EspressoBuffer>();

        size_t elms() const { return w * h * c * n; }
    };

    struct SubPlan {
        void *plan = nullptr;
        EspressoNetHandle net = {};
        std::vector<BlobSpec> inputs;
        std::vector<BlobSpec> outputs;
        std::array<size_t, 4> shape_key{0, 0, 0, 0};
    };

    std::mutex mu;
    std::string net_path;
    std::string orig_net_path;
    std::string fail_reason;
    void *plan = nullptr;
    EspressoNetHandle net = {};
    std::vector<BlobSpec> inputs;
    std::vector<BlobSpec> outputs;
    std::vector<std::unique_ptr<SubPlan>> shape_cache;
    /* Espresso names an ANE procedure "<segment>@<configuration>" (e.g. "0@img_input_1_4_1_32_1000_"),
     * so the published name map needs one entry per configuration of the .espresso.net. */
    int segment = 0;
    std::vector<std::string> config_names;
    bool ready = false;

    void evict_idle_plans() {
        std::lock_guard<std::mutex> lk(mu);
        auto &api = g_espresso_cpu_api();
        if (!api.plan_destroy) return;
        std::lock_guard<std::mutex> clk(api.ctx_mu);
        bool plan_in_cache = false;
        for (auto &sp : shape_cache) {
            if (sp && sp->plan) {
                if (sp->plan == plan) plan_in_cache = true;
                api.plan_destroy(sp->plan);
                --api.live_plans;
                sp->plan = nullptr;
            }
        }
        shape_cache.clear();
        if (plan && !plan_in_cache) {
            api.plan_destroy(plan);
            --api.live_plans;
        }
        plan = nullptr;
    }

    size_t active_subplan_count() {
        std::lock_guard<std::mutex> lk(mu);
        return shape_cache.size() + (plan != nullptr ? 1u : 0u);
    }

    ~EspressoCpuPlan() {
        evict_idle_plans();
    }

    static bool bind_blob(EspressoCpuApi &api, EspressoNetHandle net, const char *name,
                          bool is_output, EspressoBuffer &out_buf) {
        out_buf = EspressoBuffer{};
        int mode = is_output ? 0x20000 : 0x10000;
        if (api.bind_buffer(net, name, &out_buf, mode, 0x10000, 0x10000) == 0 && out_buf.data != nullptr) {
            return true;
        }
        if (!is_output) {
            out_buf = EspressoBuffer{};
            if (api.bind_buffer(net, name, &out_buf, 0x20000, 0x10000, 0x10000) == 0 && out_buf.data != nullptr) {
                return true;
            }
        }
        return false;
    }

    static inline std::array<size_t, 4> make_shape_key(const std::vector<BlobSpec> &ins) {
        if (ins.empty()) return {0u, 0u, 0u, 0u};
        return {ins[0].w, ins[0].h, ins[0].c, ins[0].n};
    }

    SubPlan *find_or_build_subplan(const std::array<size_t, 4> *target_shape) {
        if (!target_shape) {
            if (!shape_cache.empty()) return shape_cache.back().get();
        } else {
            for (size_t i = 0; i < shape_cache.size(); ++i) {
                if (shape_cache[i] && shape_cache[i]->plan && shape_cache[i]->shape_key == *target_shape) {
                    if (i + 1u < shape_cache.size()) {
                        auto hit = std::move(shape_cache[i]);
                        shape_cache.erase(shape_cache.begin() + static_cast<ptrdiff_t>(i));
                        shape_cache.push_back(std::move(hit));
                    }
                    return shape_cache.back().get();
                }
            }
        }
        std::vector<std::array<size_t, 4>> ov;
        if (target_shape) ov.push_back(*target_shape);
        if (!rebuild_into_new(target_shape ? &ov : nullptr)) return nullptr;
        return shape_cache.back().get();
    }

    bool rebuild(const std::vector<std::array<size_t, 4>> *override_in_shapes) {
        return rebuild_into_new(override_in_shapes);
    }

    bool rebuild_into_new(const std::vector<std::array<size_t, 4>> *override_in_shapes) {
        auto &api = g_espresso_cpu_api();
        std::lock_guard<std::mutex> clk(api.ctx_mu);
        if (!api.ensure_locked()) {
            fail_reason = "Espresso C API unavailable";
            return false;
        }
        void *new_plan = api.create_plan(api.shared_cpu_ctx, 0);
        if (!new_plan) {
            fail_reason = "espresso_create_plan failed";
            return false;
        }
        EspressoNetHandle new_net = {};
        /* 65568 = 0x10020 (FP32 host storage) */
        if (api.plan_add_network(new_plan, net_path.c_str(), 65568, &new_net) != 0) {
            api.plan_destroy(new_plan);
            fail_reason = "espresso_plan_add_network failed";
            return false;
        }

        std::vector<BlobSpec> sp_inputs, sp_outputs;
        if (inputs.empty() && outputs.empty()) {
            for (uint64_t i = 0; i < 64u; ++i) {
                const char *nm = api.get_input_blob_name(new_net, i);
                if (!nm) break;
                BlobSpec bs;
                bs.name = nm;
                sp_inputs.push_back(std::move(bs));
            }
            for (uint64_t j = 0; j < 128u; ++j) {
                const char *nm = api.get_output_blob_name(new_net, j);
                if (!nm) break;
                BlobSpec bs;
                bs.name = nm;
                sp_outputs.push_back(std::move(bs));
            }
            if (sp_inputs.empty() || sp_outputs.empty()) {
                api.plan_destroy(new_plan);
                fail_reason = "espresso network has empty inputs/outputs";
                return false;
            }
        } else {
            for (const auto &in : inputs) {
                BlobSpec bs;
                bs.name = in.name;
                sp_inputs.push_back(std::move(bs));
            }
            for (const auto &out : outputs) {
                BlobSpec bs;
                bs.name = out.name;
                sp_outputs.push_back(std::move(bs));
            }
        }

        for (const auto &in : sp_inputs) (void)api.declare_input(new_net, in.name.c_str());
        for (const auto &out : sp_outputs) (void)api.declare_output(new_net, out.name.c_str());
        if (override_in_shapes && override_in_shapes->size() == sp_inputs.size()) {
            for (size_t i = 0; i < sp_inputs.size(); ++i) {
                const auto &sh = (*override_in_shapes)[i];
                if (api.change_blob_shape(new_net, sp_inputs[i].name.c_str(), (int)sh[0], (int)sh[1],
                                          (int)sh[2], (int)sh[3], 1) != 0) {
                    api.plan_destroy(new_plan);
                    fail_reason = "espresso_network_change_blob_shape failed";
                    return false;
                }
            }
        }
        if (api.plan_build(new_plan) != 0) {
            api.plan_destroy(new_plan);
            fail_reason = "espresso_plan_build failed";
            return false;
        }

        for (auto &in : sp_inputs) {
            if (!in.bound) in.bound = std::make_unique<EspressoBuffer>();
            if (!bind_blob(api, new_net, in.name.c_str(), false, *in.bound)) {
                api.plan_destroy(new_plan);
                fail_reason = "espresso bind input failed";
                return false;
            }
            in.w = std::max<size_t>(1u, in.bound->width);
            in.h = std::max<size_t>(1u, in.bound->height);
            in.c = std::max<size_t>(1u, in.bound->channels);
            in.n = std::max<size_t>(1u, in.bound->batch_number);
        }
        for (auto &out : sp_outputs) {
            if (!out.bound) out.bound = std::make_unique<EspressoBuffer>();
            if (!bind_blob(api, new_net, out.name.c_str(), true, *out.bound)) {
                api.plan_destroy(new_plan);
                fail_reason = "espresso bind output failed";
                return false;
            }
            out.w = std::max<size_t>(1u, out.bound->width);
            out.h = std::max<size_t>(1u, out.bound->height);
            out.c = std::max<size_t>(1u, out.bound->channels);
            out.n = std::max<size_t>(1u, out.bound->batch_number);
        }

        auto sp = std::make_unique<SubPlan>();
        sp->plan = new_plan;
        sp->net = new_net;
        sp->shape_key = make_shape_key(sp_inputs);
        /* Keep bound cache size bounded (evict oldest if >= kMaxShapeCache). */
        while (shape_cache.size() >= kMaxShapeCache) {
            if (shape_cache[0] && shape_cache[0]->plan) {
                if (plan == shape_cache[0]->plan) plan = nullptr;
                api.plan_destroy(shape_cache[0]->plan);
                --api.live_plans;
            }
            shape_cache.erase(shape_cache.begin());
        }
        if (inputs.empty() || inputs[0].elms() == 0u) {
            inputs.clear();
            outputs.clear();
            inputs.reserve(sp_inputs.size());
            outputs.reserve(sp_outputs.size());
            for (const auto &in : sp_inputs) {
                BlobSpec bs; bs.name = in.name; bs.w = in.w; bs.h = in.h; bs.c = in.c; bs.n = in.n;
                inputs.push_back(std::move(bs));
            }
            for (const auto &out : sp_outputs) {
                BlobSpec bs; bs.name = out.name; bs.w = out.w; bs.h = out.h; bs.c = out.c; bs.n = out.n;
                outputs.push_back(std::move(bs));
            }
        }
        sp->inputs = std::move(sp_inputs);
        sp->outputs = std::move(sp_outputs);
        plan = sp->plan;
        net = sp->net;
        shape_cache.push_back(std::move(sp));
        ++api.live_plans;
        ready = true;
        return true;
    }
};

static inline float esp_f16_to_f32(uint16_t u) {
    __fp16 h;
    memcpy(&h, &u, sizeof(h));
    return (float)h;
}

static inline uint16_t esp_f32_to_f16(float v) {
    __fp16 h = (__fp16)v;
    uint16_t u = 0;
    memcpy(&u, &h, sizeof(u));
    return u;
}

static inline NSString *resolve_espresso_net_path(NSURL *url) {
    if (!url || !url.path) return nil;
    NSString *p = url.path;
    NSFileManager *fm = [NSFileManager defaultManager];
    BOOL isDir = NO;
    if ([fm fileExistsAtPath:p isDirectory:&isDir]) {
        if (!isDir && [p hasSuffix:@".espresso.net"]) return p;
        if (isDir) {
            NSString *cand = [p stringByAppendingPathComponent:@"model.espresso.net"];
            if ([fm fileExistsAtPath:cand isDirectory:&isDir] && !isDir) return cand;
            // Some clients hand over the segment's input directory or its parent.
            NSString *inputs = p;
            if ([p.lastPathComponent isEqual:@"segment_0__ane"]) inputs = [p stringByAppendingPathComponent:@"inputs"];
            else if (![p.lastPathComponent isEqual:@"inputs"])
                inputs = [p stringByAppendingPathComponent:@"segment_0__ane/inputs"];
            NSString *found = nil;
            for (NSString *name in [fm contentsOfDirectoryAtPath:inputs error:nil]) {
                if (![name hasSuffix:@".espresso.net"]) continue;
                NSString *path = [inputs stringByAppendingPathComponent:name];
                if (![fm fileExistsAtPath:path isDirectory:&isDir] || isDir) continue;
                if (found) return nil;
                found = path;
            }
            return found;
        }
    }
    return nil;
}

/* Espresso's ANE engine loads one *segment* of an .espresso.net at a time and names the
 * segment's boundary blobs in the _ANEModel key, e.g.
 *   {"isegment":0,"inputs":{"img_input":{...}},"outputs":{"output.3":{...}}}
 * The ANE request is then built from exactly those blob names, so the CPU plan must expose
 * them (output.3 is an internal blob) instead of the network's own inputs/outputs. */
struct EspressoSegmentSpec {
    int segment = 0;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    bool empty() const { return inputs.empty() && outputs.empty(); }
};

static inline NSData *decode_espresso_file_data(NSString *path) {
    if (!path) return nil;
    NSData *raw = [NSData dataWithContentsOfFile:path];
    if (!raw || raw.length == 0) return nil;
    const uint8_t *bytes = static_cast<const uint8_t *>(raw.bytes);
    if (bytes[0] == '{' || bytes[0] == '[' || raw.length < 28u || memcmp(bytes, "pbze", 4) != 0) {
        return raw;
    }
    using DecodeFn = size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *, int);
    static DecodeFn s_decode = nullptr;
    static std::once_flag once;
    std::call_once(once, []() {
        void *dl = dlopen("/usr/lib/libcompression.dylib", RTLD_LAZY | RTLD_LOCAL);
        if (dl) s_decode = reinterpret_cast<DecodeFn>(dlsym(dl, "compression_decode_buffer"));
    });
    if (!s_decode) return nil;
    size_t bvx_off = raw.length;
    for (size_t i = 4u; i + 4u <= raw.length; ++i) {
        if (bytes[i] == 'b' && bytes[i + 1] == 'v' && bytes[i + 2] == 'x') {
            bvx_off = i;
            break;
        }
    }
    if (bvx_off >= raw.length) return nil;
    for (size_t cap = 4u * 1024u * 1024u; cap <= 32u * 1024u * 1024u; cap *= 2u) {
        std::vector<uint8_t> dst(cap);
        size_t n = s_decode(dst.data(), dst.size(), bytes + bvx_off, raw.length - bvx_off, nullptr, 0x801 /* LZFSE */);
        if (n > 0u && n < cap) {
            return [NSData dataWithBytes:dst.data() length:n];
        }
    }
    return nil;
}

static inline uint64_t esp_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0u; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static inline NSString *maybe_materialize_espresso_subnetwork(NSString *origNetPath,
                                                              const EspressoSegmentSpec *seg,
                                                              std::vector<std::string> &outConfigs) {
    outConfigs.clear();
    if (!origNetPath) return nil;
    NSData *netData = decode_espresso_file_data(origNetPath);
    if (!netData) return nil;
    NSDictionary *netDict = [NSJSONSerialization JSONObjectWithData:netData options:0 error:nil];
    if (![netDict isKindOfClass:[NSDictionary class]]) return nil;

    NSDictionary *cfgs = netDict[@"configurations"];
    if ([cfgs isKindOfClass:[NSDictionary class]]) {
        for (NSString *k in [[cfgs allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
            if ([k isKindOfClass:[NSString class]] && k.length > 0) outConfigs.push_back([k UTF8String]);
        }
    }

    if (!seg || seg->empty()) return nil;
    NSArray *layers = netDict[@"layers"];
    if (![layers isKindOfClass:[NSArray class]] || layers.count == 0) return nil;

    std::unordered_map<std::string, size_t> prodMap;
    prodMap.reserve(layers.count * 2u);
    for (NSUInteger idx = 0; idx < layers.count; ++idx) {
        NSDictionary *l = layers[idx];
        if (![l isKindOfClass:[NSDictionary class]]) continue;
        NSString *top = l[@"top"];
        if ([top isKindOfClass:[NSString class]] && top.length > 0) {
            for (NSString *t in [top componentsSeparatedByString:@","]) {
                if (t.length > 0) prodMap[[t UTF8String]] = static_cast<size_t>(idx);
            }
        }
    }

    std::unordered_set<std::string> inSet(seg->inputs.begin(), seg->inputs.end());
    std::unordered_set<std::string> outSet(seg->outputs.begin(), seg->outputs.end());
    std::vector<bool> needed(layers.count, false);
    std::vector<size_t> stack;
    for (const auto &oname : seg->outputs) {
        if (inSet.count(oname)) continue;
        auto it = prodMap.find(oname);
        if (it == prodMap.end()) return nil;
        stack.push_back(it->second);
    }
    if (stack.empty()) return nil;

    while (!stack.empty()) {
        size_t idx = stack.back();
        stack.pop_back();
        if (needed[idx]) continue;
        needed[idx] = true;
        NSDictionary *l = layers[idx];
        NSString *bot = l[@"bottom"];
        if ([bot isKindOfClass:[NSString class]] && bot.length > 0) {
            for (NSString *b in [bot componentsSeparatedByString:@","]) {
                if (b.length == 0) continue;
                std::string bs = [b UTF8String];
                if (inSet.count(bs)) continue;
                auto it = prodMap.find(bs);
                if (it != prodMap.end() && !needed[it->second]) {
                    stack.push_back(it->second);
                }
            }
        }
    }

    size_t keptCount = 0u;
    for (bool f : needed) {
        if (f) ++keptCount;
    }
    if (keptCount == 0u) return nil;

    /* Verify topological completeness: all bottoms in kept layers are either in inSet or produced by an earlier kept layer. */
    std::unordered_set<std::string> produced = inSet;
    std::unordered_set<std::string> usedBlobs = inSet;
    usedBlobs.insert(outSet.begin(), outSet.end());
    NSMutableArray *keptLayers = [NSMutableArray arrayWithCapacity:keptCount];
    for (NSUInteger idx = 0; idx < layers.count; ++idx) {
        if (!needed[idx]) continue;
        NSDictionary *origL = layers[idx];
        NSString *bot = origL[@"bottom"];
        if ([bot isKindOfClass:[NSString class]] && bot.length > 0) {
            for (NSString *b in [bot componentsSeparatedByString:@","]) {
                if (b.length == 0) continue;
                std::string bs = [b UTF8String];
                if (!produced.count(bs)) {
                    return nil;
                }
                usedBlobs.insert(bs);
            }
        }
        NSMutableDictionary *nl = [origL mutableCopy];
        bool hitsOut = false;
        NSString *top = origL[@"top"];
        if ([top isKindOfClass:[NSString class]] && top.length > 0) {
            for (NSString *t in [top componentsSeparatedByString:@","]) {
                if (t.length == 0) continue;
                std::string ts = [t UTF8String];
                produced.insert(ts);
                usedBlobs.insert(ts);
                if (outSet.count(ts)) hitsOut = true;
            }
        }
        NSDictionary *origAttrs = origL[@"attributes"];
        NSMutableDictionary *newAttrs = [origAttrs isKindOfClass:[NSDictionary class]] ? [origAttrs mutableCopy] : [NSMutableDictionary dictionary];
        if (hitsOut) newAttrs[@"is_output"] = @1;
        else [newAttrs removeObjectForKey:@"is_output"];
        if (newAttrs.count > 0) nl[@"attributes"] = newAttrs;
        else [nl removeObjectForKey:@"attributes"];
        [keptLayers addObject:nl];
    }

    /* Check that every requested seg output is actually produced */
    for (const auto &oname : seg->outputs) {
        if (!produced.count(oname)) return nil;
    }

    if (keptCount == layers.count) return origNetPath;
    std::string sig = std::string([origNetPath UTF8String]) + "|seg=" + std::to_string(seg->segment) + "|in=";
    for (const auto &s : seg->inputs) sig += s + ",";
    sig += "|out=";
    for (const auto &s : seg->outputs) sig += s + ",";
    char hexBuf[32];
    snprintf(hexBuf, sizeof(hexBuf), "%016llx", (unsigned long long)esp_fnv1a_64(sig.data(), sig.size()));

    NSString *subDir = [NSString stringWithFormat:@"/var/db/x1e-ane/esp_sub_%s.d", hexBuf];
    NSString *subNetPath = [subDir stringByAppendingPathComponent:@"sub.espresso.net"];
    NSString *subShpPath = [subDir stringByAppendingPathComponent:@"sub.espresso.shape"];
    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:subDir withIntermediateDirectories:YES attributes:nil error:nil];

    NSString *storageName = netDict[@"storage"];
    if ([storageName isKindOfClass:[NSString class]] && storageName.length > 0) {
        NSString *origDir = [origNetPath stringByDeletingLastPathComponent];
        NSString *wtSrc = [origDir stringByAppendingPathComponent:storageName];
        NSString *wtDst = [subDir stringByAppendingPathComponent:storageName];
        if ([fm fileExistsAtPath:wtSrc]) {
            NSString *existingDest = [fm destinationOfSymbolicLinkAtPath:wtDst error:nil];
            if (!existingDest || ![existingDest isEqualToString:wtSrc]) {
                [fm removeItemAtPath:wtDst error:nil];
                [fm createSymbolicLinkAtPath:wtDst withDestinationPath:wtSrc error:nil];
            }
        }
    }

    if ([fm fileExistsAtPath:subNetPath]) {
        return subNetPath;
    }

    NSMutableDictionary *subNet = [netDict mutableCopy];
    subNet[@"layers"] = keptLayers;
    NSData *outNetJson = [NSJSONSerialization dataWithJSONObject:subNet options:0 error:nil];
    if (!outNetJson) return nil;

    NSString *origShpPath = nil;
    if ([origNetPath hasSuffix:@".espresso.net"]) {
        origShpPath = [[origNetPath substringToIndex:origNetPath.length - 13] stringByAppendingString:@".espresso.shape"];
    }
    if (origShpPath && [fm fileExistsAtPath:origShpPath]) {
        NSData *shpData = decode_espresso_file_data(origShpPath);
        NSDictionary *shpDict = shpData ? [NSJSONSerialization JSONObjectWithData:shpData options:0 error:nil] : nil;
        NSDictionary *layerShapes = [shpDict isKindOfClass:[NSDictionary class]] ? shpDict[@"layer_shapes"] : nil;
        if ([layerShapes isKindOfClass:[NSDictionary class]]) {
            NSMutableDictionary *subLayerShapes = [NSMutableDictionary dictionary];
            for (const auto &bn : usedBlobs) {
                NSString *k = [NSString stringWithUTF8String:bn.c_str()];
                id v = layerShapes[k];
                if (v) subLayerShapes[k] = v;
            }
            NSDictionary *subShp = @{@"layer_shapes": subLayerShapes};
            NSData *outShpJson = [NSJSONSerialization dataWithJSONObject:subShp options:0 error:nil];
            if (outShpJson) {
                [outShpJson writeToFile:subShpPath atomically:YES];
            }
        }
    }
    if (![outNetJson writeToFile:subNetPath atomically:YES]) return nil;
    fprintf(stderr, "[x1e-aned] sliced espresso subnetwork seg=%d layers=%lu->%zu path=%s\n",
            seg->segment, (unsigned long)layers.count, keptCount, [subNetPath UTF8String]);
    return subNetPath;
}

static inline std::shared_ptr<EspressoCpuPlan> compile_espresso_cpu_from_url(NSURL *url,
                                                                             const EspressoSegmentSpec *seg = nullptr) {
    NSString *netPath = resolve_espresso_net_path(url);
    if (!netPath) return nullptr;
    auto ep = std::make_shared<EspressoCpuPlan>();
    if (seg) ep->segment = seg->segment;
    NSString *slicedPath = maybe_materialize_espresso_subnetwork(netPath, seg, ep->config_names);
    ep->orig_net_path = [netPath UTF8String];
    if (seg && !slicedPath) {
        // Opaque Espresso files can still expose the entire requested boundary.
        // Accept only a name-for-name match, never silently run a larger graph.
        auto whole = compile_espresso_cpu_from_url(url);
        auto matches = [](const auto &blobs, const auto &names) {
            if (blobs.size() != names.size()) return false;
            for (const auto &b : blobs) {
                if (std::find(names.begin(), names.end(), b.name) == names.end()) return false;
            }
            return true;
        };
        if (!whole || !whole->ready || !matches(whole->inputs, seg->inputs) || !matches(whole->outputs, seg->outputs)) {
            ep->fail_reason = "cannot resolve Espresso segment boundary";
            return ep;
        }
    }
    ep->net_path = slicedPath ? [slicedPath UTF8String] : ep->orig_net_path;
    if (seg && !seg->inputs.empty() && !seg->outputs.empty()) {
        for (const auto &n : seg->inputs) {
            EspressoCpuPlan::BlobSpec bs;
            bs.name = n;
            ep->inputs.push_back(std::move(bs));
        }
        for (const auto &n : seg->outputs) {
            EspressoCpuPlan::BlobSpec bs;
            bs.name = n;
            ep->outputs.push_back(std::move(bs));
        }
    }
    (void)ep->rebuild(nullptr);
    return ep;
}

static inline size_t iosurface_logical_elms(IOSurfaceRef srf) {
    if (!srf) return 0u;
    OSType fmt = IOSurfaceGetPixelFormat(srf);
    size_t bpe = IOSurfaceGetBytesPerElement(srf);
    size_t w = IOSurfaceGetWidth(srf);
    size_t h = IOSurfaceGetHeight(srf);
    size_t alloc_sz = IOSurfaceGetAllocSize(srf);
    bool is_f32 = (fmt == 0x4C303066u /* 'L00f' */) || (fmt == 0 && bpe == 4u);
    size_t esz = is_f32 ? 4u : 2u;
    if (w > 0 && h > 0) return w * h;
    return alloc_sz / esz;
}

static inline void read_iosurface_to_esp_buf(IOSurfaceRef srf, const EspressoCpuPlan::BlobSpec &bs) {
    if (!srf || !bs.bound || !bs.bound->data) return;
    const size_t W = bs.w, H = bs.h, C = bs.c, N = bs.n;
    const size_t total = W * H * C * N;
    const EspressoBuffer &eb = *bs.bound;
    const size_t sw = eb.stride_width ? eb.stride_width : 1u;
    const size_t sh = eb.stride_height ? eb.stride_height : W * sw;
    const size_t sc = eb.stride_channels ? eb.stride_channels : H * sh;
    const size_t sn = eb.stride_batch_number ? eb.stride_batch_number : C * sc;
    const bool compact = (sw == 1u && sh == W && sc == W * H && sn == W * H * C);

    float *dst = reinterpret_cast<float *>(eb.data);
    std::vector<float> tmp;
    if (!compact) tmp.resize(total);
    float *lin = compact ? dst : tmp.data();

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

    if (base) {
        if (w_srf > 0 && h_srf > 1 && bpr >= w_srf * esz && (h_srf - 1u) * bpr + w_srf * esz <= alloc_sz &&
            w_srf * h_srf >= total) {
            size_t done = 0u;
            for (size_t r = 0u; r < h_srf && done < total; ++r) {
                const uint8_t *row = base + r * bpr;
                size_t cnt = std::min<size_t>(w_srf, total - done);
                if (is_f32) {
                    memcpy(lin + done, row, cnt * 4u);
                } else {
                    const uint16_t *u = (const uint16_t *)row;
                    for (size_t c = 0u; c < cnt; ++c) lin[done + c] = esp_f16_to_f32(u[c]);
                }
                done += cnt;
            }
        } else if (is_f32) {
            size_t cnt = std::min<size_t>(total, alloc_sz / 4u);
            memcpy(lin, base, cnt * 4u);
        } else {
            size_t cnt = std::min<size_t>(total, alloc_sz / 2u);
            const uint16_t *u = (const uint16_t *)base;
            for (size_t i = 0u; i < cnt; ++i) lin[i] = esp_f16_to_f32(u[i]);
        }
    }
    IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);

    if (!compact) {
        size_t idx = 0u;
        for (size_t ni = 0u; ni < N; ++ni) {
            for (size_t ci = 0u; ci < C; ++ci) {
                for (size_t hi = 0u; hi < H; ++hi) {
                    for (size_t wi = 0u; wi < W; ++wi) {
                        dst[ni * sn + ci * sc + hi * sh + wi * sw] = lin[idx++];
                    }
                }
            }
        }
    }
}

static inline void write_esp_buf_to_iosurface(const EspressoCpuPlan::BlobSpec &bs, IOSurfaceRef srf) {
    if (!srf || !bs.bound || !bs.bound->data) return;
    const size_t W = bs.w, H = bs.h, C = bs.c, N = bs.n;
    const size_t total = W * H * C * N;
    const EspressoBuffer &eb = *bs.bound;
    const size_t sw = eb.stride_width ? eb.stride_width : 1u;
    const size_t sh = eb.stride_height ? eb.stride_height : W * sw;
    const size_t sc = eb.stride_channels ? eb.stride_channels : H * sh;
    const size_t sn = eb.stride_batch_number ? eb.stride_batch_number : C * sc;
    const bool compact = (sw == 1u && sh == W && sc == W * H && sn == W * H * C);

    const float *src = reinterpret_cast<const float *>(eb.data);
    std::vector<float> tmp;
    const float *lin = src;
    if (!compact) {
        tmp.resize(total);
        size_t idx = 0u;
        for (size_t ni = 0u; ni < N; ++ni) {
            for (size_t ci = 0u; ci < C; ++ci) {
                for (size_t hi = 0u; hi < H; ++hi) {
                    for (size_t wi = 0u; wi < W; ++wi) {
                        tmp[idx++] = src[ni * sn + ci * sc + hi * sh + wi * sw];
                    }
                }
            }
        }
        lin = tmp.data();
    }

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
        if (w_srf > 0 && h_srf > 1 && bpr >= w_srf * esz && (h_srf - 1u) * bpr + w_srf * esz <= alloc_sz &&
            w_srf * h_srf >= total) {
            size_t done = 0u;
            for (size_t r = 0u; r < h_srf && done < total; ++r) {
                uint8_t *row = base + r * bpr;
                size_t cnt = std::min<size_t>(w_srf, total - done);
                if (is_f32) {
                    memcpy(row, lin + done, cnt * 4u);
                } else {
                    uint16_t *u = (uint16_t *)row;
                    for (size_t c = 0u; c < cnt; ++c) u[c] = esp_f32_to_f16(lin[done + c]);
                }
                done += cnt;
            }
        } else if (is_f32) {
            size_t cnt = std::min<size_t>(total, alloc_sz / 4u);
            memcpy(base, lin, cnt * 4u);
        } else {
            size_t cnt = std::min<size_t>(total, alloc_sz / 2u);
            uint16_t *u = (uint16_t *)base;
            for (size_t i = 0u; i < cnt; ++i) u[i] = esp_f32_to_f16(lin[i]);
        }
    }
    IOSurfaceUnlock(srf, 0, nullptr);
}

static inline size_t esp_align_up_4k(size_t n) {
    return (n + 4095u) & ~4095ULL;
}

static inline bool esp_use_bpr64(size_t W, size_t rows, size_t raw_cap_bytes, size_t &out_bpr64) {
    out_bpr64 = ((W * 2u) + 63u) & ~63u;
    if (rows > 1u && W > 0u && ((W * 2u) % 64u) != 0u) {
        const size_t raw64 = out_bpr64 * rows;
        if (raw_cap_bytes >= raw64) return true;
    }
    return false;
}

static inline void read_raw_bytes_to_esp_buf(const uint8_t *raw, size_t raw_sz, const EspressoCpuPlan::BlobSpec &bs) {
    if (!raw || raw_sz == 0u || !bs.bound || !bs.bound->data) return;
    const size_t W = bs.w, H = bs.h, C = bs.c, N = bs.n;
    const size_t total = W * H * C * N;
    const size_t rows = H * C * N;
    const EspressoBuffer &eb = *bs.bound;
    const size_t sw = eb.stride_width ? eb.stride_width : 1u;
    const size_t sh = eb.stride_height ? eb.stride_height : W * sw;
    const size_t sc = eb.stride_channels ? eb.stride_channels : H * sh;
    const size_t sn = eb.stride_batch_number ? eb.stride_batch_number : C * sc;
    const bool compact = (sw == 1u && sh == W && sc == W * H && sn == W * H * C);

    float *dst = reinterpret_cast<float *>(eb.data);
    std::vector<float> tmp;
    if (!compact) tmp.resize(total);
    float *lin = compact ? dst : tmp.data();

    size_t bpr64 = 0u;
    if (esp_use_bpr64(W, rows, raw_sz, bpr64)) {
        for (size_t r = 0u; r < rows; ++r) {
            if (r * bpr64 + W * 2u > raw_sz) break;
            const uint16_t *u = reinterpret_cast<const uint16_t *>(raw + r * bpr64);
            for (size_t c = 0u; c < W; ++c) lin[r * W + c] = esp_f16_to_f32(u[c]);
        }
    } else {
        size_t cnt = std::min<size_t>(total, raw_sz / 2u);
        const uint16_t *u = reinterpret_cast<const uint16_t *>(raw);
        for (size_t i = 0u; i < cnt; ++i) lin[i] = esp_f16_to_f32(u[i]);
    }

    if (!compact) {
        size_t idx = 0u;
        for (size_t ni = 0u; ni < N; ++ni) {
            for (size_t ci = 0u; ci < C; ++ci) {
                for (size_t hi = 0u; hi < H; ++hi) {
                    for (size_t wi = 0u; wi < W; ++wi) {
                        dst[ni * sn + ci * sc + hi * sh + wi * sw] = lin[idx++];
                    }
                }
            }
        }
    }
}

static inline void write_esp_buf_to_raw_bytes(const EspressoCpuPlan::BlobSpec &bs,
                                              size_t cap_bytes,
                                              std::vector<uint8_t> &out) {
    out.clear();
    if (!bs.bound || !bs.bound->data || cap_bytes == 0u) return;
    const size_t W = bs.w, H = bs.h, C = bs.c, N = bs.n;
    const size_t total = W * H * C * N;
    const size_t rows = H * C * N;
    const EspressoBuffer &eb = *bs.bound;
    const size_t sw = eb.stride_width ? eb.stride_width : 1u;
    const size_t sh = eb.stride_height ? eb.stride_height : W * sw;
    const size_t sc = eb.stride_channels ? eb.stride_channels : H * sh;
    const size_t sn = eb.stride_batch_number ? eb.stride_batch_number : C * sc;
    const bool compact = (sw == 1u && sh == W && sc == W * H && sn == W * H * C);

    const float *src = reinterpret_cast<const float *>(eb.data);
    std::vector<float> tmp;
    const float *lin = src;
    if (!compact) {
        tmp.resize(total);
        size_t idx = 0u;
        for (size_t ni = 0u; ni < N; ++ni) {
            for (size_t ci = 0u; ci < C; ++ci) {
                for (size_t hi = 0u; hi < H; ++hi) {
                    for (size_t wi = 0u; wi < W; ++wi) {
                        tmp[idx++] = src[ni * sn + ci * sc + hi * sh + wi * sw];
                    }
                }
            }
        }
        lin = tmp.data();
    }

    size_t bpr64 = 0u;
    if (esp_use_bpr64(W, rows, cap_bytes, bpr64)) {
        out.assign(std::min(cap_bytes, rows * bpr64), 0u);
        for (size_t r = 0u; r < rows; ++r) {
            if (r * bpr64 + W * 2u > out.size()) break;
            uint16_t *u = reinterpret_cast<uint16_t *>(out.data() + r * bpr64);
            for (size_t c = 0u; c < W; ++c) u[c] = esp_f32_to_f16(lin[r * W + c]);
        }
    } else {
        size_t cnt = std::min<size_t>(total, cap_bytes / 2u);
        out.resize(cnt * 2u);
        uint16_t *u = reinterpret_cast<uint16_t *>(out.data());
        for (size_t i = 0u; i < cnt; ++i) u[i] = esp_f32_to_f16(lin[i]);
    }
}

static inline std::vector<uint32_t> extract_espresso_config_widths(const std::vector<std::string> &config_names) {
    std::vector<uint32_t> cfg_ws;
    for (const auto &cn : config_names) {
        size_t end = cn.size();
        while (end > 0u && cn[end - 1u] == '_') --end;
        size_t beg = end;
        while (beg > 0u && isdigit((unsigned char)cn[beg - 1u])) --beg;
        if (beg < end) {
            uint32_t cw = static_cast<uint32_t>(strtoul(cn.substr(beg, end - beg).c_str(), nullptr, 10));
            if (cw > 0u) cfg_ws.push_back(cw);
        }
    }
    std::sort(cfg_ws.begin(), cfg_ws.end());
    cfg_ws.erase(std::unique(cfg_ws.begin(), cfg_ws.end()), cfg_ws.end());
    return cfg_ws;
}

static inline uint32_t resolve_espresso_width_from_sizes(uint32_t def_w,
                                                         uint32_t hcn,
                                                         uint32_t out_w0,
                                                         uint32_t out_n0,
                                                         const std::vector<uint32_t> &known_ws,
                                                         size_t in_raw_sz,
                                                         size_t out_raw_cap,
                                                         bool *out_ambiguous = nullptr) {
    if (out_ambiguous) *out_ambiguous = false;
    if (hcn == 0u || def_w == 0u || in_raw_sz == 0u) return def_w;

    auto align4k = [](size_t n) -> size_t { return (n + 4095u) & ~4095ULL; };
    auto matches_w = [&](uint32_t w) -> bool {
        size_t bpr64 = 0u;
        size_t cmp_sz = static_cast<size_t>(w) * hcn * 2u;
        if (in_raw_sz == cmp_sz || in_raw_sz == align4k(cmp_sz)) return true;
        if (esp_use_bpr64(w, hcn, in_raw_sz, bpr64) &&
            (in_raw_sz == bpr64 * hcn || in_raw_sz == align4k(bpr64 * hcn))) {
            return true;
        }
        return false;
    };

    if (!known_ws.empty()) {
        std::vector<uint32_t> cands;
        for (uint32_t cw : known_ws) {
            if (matches_w(cw)) cands.push_back(cw);
        }
        if (cands.size() == 1u) return cands[0];
        if (cands.size() > 1u) {
            if (out_raw_cap > 0u && out_w0 > 0u && out_n0 > 0u) {
                std::vector<uint32_t> exact;
                for (uint32_t cw : cands) {
                    size_t est_h = (cw + 3u) / 4u;
                    size_t est_out = static_cast<size_t>(out_n0) * out_w0 * est_h * 2u;
                    if (out_raw_cap == est_out || out_raw_cap == align4k(est_out)) exact.push_back(cw);
                }
                if (exact.size() == 1u) return exact[0];
                if (!exact.empty()) {
                    if (out_ambiguous && exact.size() > 1u) *out_ambiguous = true;
                    return exact[0];
                }
            }
            if (out_ambiguous) *out_ambiguous = true;
            for (uint32_t cw : cands) if (cw == def_w) return def_w;
            return cands[0];
        }
    }

    if (!matches_w(def_w)) {
        size_t surf_elms = in_raw_sz / 2u;
        if ((surf_elms % hcn) == 0u && surf_elms > 0u) {
            return std::max<uint32_t>(1u, static_cast<uint32_t>(surf_elms / hcn));
        }
    }
    return def_w;
}

static inline uint32_t resolve_espresso_width_for_surfaces(IOSurfaceRef in_srf,
                                                           size_t in_raw_sz,
                                                           size_t out_raw_cap,
                                                           uint32_t def_w,
                                                           uint32_t hcn,
                                                           uint32_t out_w0,
                                                           uint32_t out_n0,
                                                           const std::vector<uint32_t> &known_ws,
                                                           bool *out_ambiguous = nullptr) {
    if (out_ambiguous) *out_ambiguous = false;
    if (hcn == 0u || def_w == 0u) return def_w;
    if (in_srf) {
        size_t w_srf = IOSurfaceGetWidth(in_srf);
        size_t h_srf = IOSurfaceGetHeight(in_srf);
        size_t alloc_sz = IOSurfaceGetAllocSize(in_srf);
        size_t surf_elms = iosurface_logical_elms(in_srf);
        if (w_srf > 0u && h_srf == hcn) {
            return static_cast<uint32_t>(w_srf);
        }
        size_t bpr64_tmp = 0u;
        bool is_w0_bpr64 = esp_use_bpr64(def_w, hcn, alloc_sz, bpr64_tmp) &&
                           (alloc_sz == bpr64_tmp * hcn ||
                            alloc_sz == esp_align_up_4k(bpr64_tmp * hcn) ||
                            surf_elms * 2u == bpr64_tmp * hcn);
        if (surf_elms > 0u && surf_elms != static_cast<size_t>(def_w) * hcn && !is_w0_bpr64 &&
            (surf_elms % hcn) == 0u) {
            return std::max<uint32_t>(1u, static_cast<uint32_t>(surf_elms / hcn));
        }
        return def_w;
    }
    return resolve_espresso_width_from_sizes(def_w, hcn, out_w0, out_n0, known_ws,
                                             in_raw_sz, out_raw_cap, out_ambiguous);
}

static inline bool run_espresso_cpu_surface_ids(const std::shared_ptr<EspressoCpuPlan> &ep,
                                                const uint32_t *in_sids, size_t n_in,
                                                const uint32_t *out_sids, size_t n_out,
                                                const char **err_msg, RawOutputLayout *raw_layouts = nullptr) {
    if (err_msg) *err_msg = nullptr;
    if (!ep || !ep->ready) {
        if (err_msg) *err_msg = ep ? ep->fail_reason.c_str() : "espresso cpu plan not ready";
        return false;
    }
    if (n_in != ep->inputs.size() || n_out != ep->outputs.size()) {
        if (err_msg) *err_msg = "espresso cpu io count mismatch";
        return false;
    }
    std::lock_guard<std::mutex> lk(ep->mu);
    auto &api = g_espresso_cpu_api();

    std::vector<IOSurfaceRef> in_srfs(n_in, nullptr), out_srfs(n_out, nullptr);
    std::vector<std::vector<uint8_t>> in_raws(n_in);
    std::vector<size_t> out_caps(n_out, 0u);
    auto release_srfs = [&]() {
        for (auto s : in_srfs) if (s) CFRelease(s);
        for (auto s : out_srfs) if (s) CFRelease(s);
    };
    for (size_t i = 0u; i < n_in; ++i) {
        if (!in_sids[i]) {
            release_srfs();
            if (err_msg) *err_msg = "espresso cpu null input surface id";
            return false;
        }
        in_srfs[i] = IOSurfaceLookup(in_sids[i]);
        if (!in_srfs[i] && !dsp_read_iosurface_bytes(in_sids[i], in_raws[i])) {
            release_srfs();
            if (err_msg) *err_msg = "espresso cpu cross-process input IOSurface read failed";
            return false;
        }
    }
    for (size_t j = 0u; j < n_out; ++j) {
        if (!out_sids[j]) {
            release_srfs();
            if (err_msg) *err_msg = "espresso cpu null output surface id";
            return false;
        }
        out_srfs[j] = IOSurfaceLookup(out_sids[j]);
        if (!out_srfs[j] && !dsp_query_iosurface_size(out_sids[j], out_caps[j])) {
            release_srfs();
            if (err_msg) *err_msg = "espresso cpu cross-process output IOSurface query failed";
            return false;
        }
    }

    /* Handle enumerated / dynamic widths with per-shape subplan cache (avoids rebuilding on alternating widths),
     * without misclassifying static bpr64/4K-aligned ANE IOSurface layouts (e.g. W=16 -> bpr64=64) as dynamic width. */
    std::array<size_t, 4> want_shape = {ep->inputs[0].w, ep->inputs[0].h, ep->inputs[0].c, ep->inputs[0].n};
    if (n_in == 1u) {
        const uint32_t w0 = static_cast<uint32_t>(ep->inputs[0].w);
        const uint32_t hcn = static_cast<uint32_t>(ep->inputs[0].h * ep->inputs[0].c * ep->inputs[0].n);
        if (hcn > 0u && w0 > 0u) {
            std::vector<uint32_t> cfg_ws = extract_espresso_config_widths(ep->config_names);
            uint32_t out_w0 = (!ep->outputs.empty() && ep->outputs[0].w > 0u) ? static_cast<uint32_t>(ep->outputs[0].w) : 192u;
            uint32_t out_n0 = (!ep->outputs.empty() && ep->outputs[0].n > 0u) ? static_cast<uint32_t>(ep->outputs[0].n) : static_cast<uint32_t>(ep->inputs[0].n);
            size_t out_cap0 = (!out_srfs.empty() && out_srfs[0]) ? IOSurfaceGetAllocSize(out_srfs[0])
                              : ((!out_caps.empty()) ? out_caps[0] : 0u);
            want_shape[0] = resolve_espresso_width_for_surfaces(
                in_srfs[0], in_raws[0].size(), out_cap0, w0, hcn, out_w0, out_n0, cfg_ws, nullptr);
        }
    }
    EspressoCpuPlan::SubPlan *sp = ep->find_or_build_subplan(&want_shape);
    if (!sp || !sp->plan) {
        release_srfs();
        if (err_msg) *err_msg = ep->fail_reason.c_str();
        return false;
    }

    for (size_t i = 0u; i < n_in; ++i) {
        if (in_srfs[i]) {
            read_iosurface_to_esp_buf(in_srfs[i], sp->inputs[i]);
        } else {
            read_raw_bytes_to_esp_buf(in_raws[i].data(), in_raws[i].size(), sp->inputs[i]);
        }
    }
    int rc = api.plan_execute_sync(sp->plan);
    if (rc != 0) {
        release_srfs();
        if (err_msg) *err_msg = "espresso_plan_execute_sync failed";
        return false;
    }
    for (size_t j = 0u; j < n_out; ++j) {
        if (out_srfs[j]) {
            write_esp_buf_to_iosurface(sp->outputs[j], out_srfs[j]);
        } else {
            std::vector<uint8_t> bytes;
            write_esp_buf_to_raw_bytes(sp->outputs[j], out_caps[j], bytes);
            const auto &spec = sp->outputs[j];
            const size_t rows = size_t(spec.h) * spec.c * spec.n;
            if (bytes.empty() || bytes.size() < rows * spec.w * 2u ||
                !dsp_write_iosurface_bytes(out_sids[j], bytes.data(), bytes.size())) {
                release_srfs();
                if (err_msg) *err_msg = "espresso cpu cross-process output IOSurface write failed";
                return false;
            }
            if (raw_layouts) raw_layouts[j] = {size_t(spec.w), rows, bytes.size()};
        }
    }
    release_srfs();
    return true;
}

} // namespace x1e_ane
