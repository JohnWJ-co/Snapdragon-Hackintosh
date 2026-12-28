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
    int (*select_configuration)(EspressoNetHandle, const char *) = nullptr;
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

    bool load_symbols() {
        if (!loaded) {
            loaded = true;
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
            select_configuration = reinterpret_cast<decltype(select_configuration)>(dlsym(dl, "espresso_network_select_configuration"));
            bind_buffer = reinterpret_cast<decltype(bind_buffer)>(dlsym(dl, "espresso_network_bind_buffer"));
            ok_syms = create_context && create_plan && plan_add_network && plan_build && plan_execute_sync &&
                      plan_destroy && context_destroy && get_input_blob_name && get_output_blob_name &&
                      declare_input && declare_output && query_blob_dimensions && bind_buffer;
        }
        return ok_syms;
    }

    bool ensure_locked() {
        ensure_daemon_no_ane_for_espresso();
        if (load_symbols() && !shared_cpu_ctx) {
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

// How the client lays out a surface. A request carries only surface ids, so this has to come from the network, by the rules
// of the client (checked on an M4 against the description of every surface of the 316 networks of the system).
struct EspressoSurface {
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
        std::string configuration;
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
    size_t combined = 0; // of segments, when the client compiles all of them as one program ("C0,1,@<configuration>")
    std::vector<std::string> config_names;
    std::vector<EspressoSurface> input_surfaces, output_surfaces;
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

    SubPlan *find_or_build_subplan(const std::string &configuration) {
        for (auto it = shape_cache.begin(); it != shape_cache.end(); ++it) {
            if ((*it)->configuration == configuration) {
                std::rotate(it, it + 1, shape_cache.end());
                return shape_cache.back().get();
            }
        }
        if (!rebuild(configuration)) return nullptr;
        return shape_cache.back().get();
    }

    bool rebuild(const std::string &configuration) {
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
        if (!configuration.empty() && (!api.select_configuration ||
            api.select_configuration(new_net, configuration.c_str()) != 0)) {
            api.plan_destroy(new_plan);
            fail_reason = "espresso_network_select_configuration failed";
            return false;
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
        sp->configuration = configuration;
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
    size_t combined = 0; // the whole network, which the client had cut into this many segments
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::vector<size_t> input_channels; // zero when the key does not say
    bool empty() const { return inputs.empty() && outputs.empty(); }
};

// Espresso files can be stored in Apple's block container: "pbz" plus a letter for the algorithm, the block size, then per
// block its expanded size, its stored size (both big endian) and the data. A block that did not shrink is stored as it is.
static inline NSData *decode_espresso_file_data(NSString *path) {
    NSData *raw = path ? [NSData dataWithContentsOfFile:path] : nil;
    if (!raw.length) return nil;
    const uint8_t *bytes = static_cast<const uint8_t *>(raw.bytes);
    const size_t size = raw.length;
    if (size < 28u || memcmp(bytes, "pbz", 3) != 0) return raw;
    int algorithm = 0;
    switch (bytes[3]) {
    case 'e': algorithm = 0x801; break; // COMPRESSION_LZFSE
    case 'x': algorithm = 0x306; break; // COMPRESSION_LZMA
    case 'z': algorithm = 0x205; break; // COMPRESSION_ZLIB
    case '4': algorithm = 0x100; break; // COMPRESSION_LZ4
    default: return nil;
    }
    using DecodeFn = size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *, int);
    static const DecodeFn decode = [] {
        void *dl = dlopen("/usr/lib/libcompression.dylib", RTLD_LAZY | RTLD_LOCAL);
        return dl ? reinterpret_cast<DecodeFn>(dlsym(dl, "compression_decode_buffer")) : nullptr;
    }();
    auto be64 = [&](size_t at) {
        uint64_t v = 0;
        for (size_t i = 0; i < 8u; ++i) v = v << 8 | bytes[at + i];
        return v;
    };
    constexpr uint64_t limit = 256u * 1024u * 1024u;
    NSMutableData *out = [NSMutableData data];
    for (size_t at = 12u; at < size;) {
        if (size - at < 16u) return nil;
        const uint64_t expanded = be64(at), stored = be64(at + 8u);
        at += 16u;
        if (!expanded || !stored || stored > size - at || expanded > limit - out.length) return nil;
        const size_t base = out.length;
        out.length = base + expanded;
        auto *dst = static_cast<uint8_t *>(out.mutableBytes) + base;
        if (!decode || decode(dst, expanded, bytes + at, stored, nullptr, algorithm) != expanded) {
            if (stored != expanded) return nil;
            memcpy(dst, bytes + at, expanded);
        }
        at += stored;
    }
    return out.length ? out : nil;
}

// Some system networks have a trailing comma, which only the JSON5 reader accepts.
static inline NSDictionary *read_espresso_json(NSString *path) {
    NSData *data = decode_espresso_file_data(path);
    id d = data ? [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingJSON5Allowed error:nil] : nil;
    return [d isKindOfClass:NSDictionary.class] ? d : nil;
}

// The blobs of video networks are exchanged as two-plane pixel buffers. Espresso lays the data out by the strides of that
// format whatever our reply says, so accepting such a network would let it write past a tensor surface.
static inline bool espresso_uses_planar_video(NSDictionary *net, const EspressoSegmentSpec *seg) {
    NSDictionary *params = net[@"numerical_parameters"];
    if (![params isKindOfClass:NSDictionary.class]) return false;
    for (NSString *blob in params) {
        NSDictionary *p = params[blob];
        NSString *formats = [p isKindOfClass:NSDictionary.class] ? p[@"supported_4cc_formats"] : nil;
        if (![formats isKindOfClass:NSString.class] || ![formats containsString:@"BiPlanar"]) continue;
        if (!seg || seg->empty()) return true;
        for (const auto *names : {&seg->inputs, &seg->outputs}) {
            if (std::find(names->begin(), names->end(), blob.UTF8String) != names->end()) return true;
        }
    }
    return false;
}

static inline EspressoSurface espresso_surface(NSDictionary *net, const std::string &blob, size_t channels, size_t wanted, bool output) {
    NSString *name = @(blob.c_str());
    auto entry = [&](NSString *table) -> NSDictionary * {
        NSDictionary *all = net[table], *d = [all isKindOfClass:NSDictionary.class] ? all[name] : nil;
        return [d isKindOfClass:NSDictionary.class] ? d : nil;
    };
    EspressoSurface s;
    s.channels = channels;
    NSDictionary *numbers = entry(@"numerical_parameters");
    NSString *format = numbers[@"supported_4cc_formats"];
    const size_t factor = [numbers[@"interleave_factor"] unsignedLongValue];
    if ([format isEqual:@"32BGRA"] && channels == 4) {
        s.type = EspressoSurface::Unsigned;
        s.interleave = 4;
    } else if ([format isEqual:@"TwoComponent16Half"] || factor > 1) {
        s.interleave = [format isEqual:@"TwoComponent16Half"] ? 2 : factor;
    } else if ([format isEqual:@"OneComponent16Half"]) {
    } else if ([numbers[@"qspec.compute_path"] intValue] == 2) {
        s.type = [numbers[@"qspec.is_signed"] boolValue] ? EspressoSurface::Signed : EspressoSurface::Unsigned;
        s.ratio = [numbers[@"qspec.ratio_to_float_model"] floatValue];
    } else if (NSDictionary *image = output ? nil : entry(@"transform_params"); [image[@"use_direct_cvpixelbuffer"] boolValue]) {
        const size_t pixel = wanted ?: channels == 3 ? 4 : channels;
        if ((pixel == 1 && channels == 1) || (pixel == 4 && (channels == 3 || channels == 4))) {
            s.type = EspressoSurface::Unsigned;
            s.channels = s.interleave = pixel;
            s.swap = pixel == 4 && ![image[@"is_network_bgr"] boolValue];
            s.scale = image[@"scale"] ? [image[@"scale"] floatValue] : 1 / 255.f;
            const bool bgr = pixel == 4 && !s.swap;
            NSString *keys[] = {pixel == 1 ? @"bias_g" : bgr ? @"bias_b" : @"bias_r", @"bias_g", bgr ? @"bias_r" : @"bias_b", @"bias_a"};
            for (int i = 0; i < 4; ++i) s.bias[i] = [image[keys[i]] floatValue];
        }
    }
    if (s.channels % s.interleave) s.interleave = 1;
    if (!(s.ratio > 0)) s.ratio = 1;
    return s;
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

// A cut can expose intermediate feature maps as inputs. Ask Espresso for
// their dimensions under each original configuration, retaining rank metadata
// from the shape file. No inference from the configuration name or area.
static inline NSDictionary *segment_configurations(NSString *path, NSDictionary *configs,
                                                   NSDictionary *layer_shapes, NSDictionary *boundary) {
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    for (NSString *name in configs) {
        NSDictionary *cfg = configs[name];
        if (![cfg isKindOfClass:NSDictionary.class]) return nil;
        NSDictionary *sources = cfg[@"input_shapes"];
        if (![sources isKindOfClass:NSDictionary.class]) return nil;
        EspressoCpuPlan probe;
        probe.net_path = path.UTF8String;
        for (NSString *source in sources) probe.inputs.emplace_back().name = source.UTF8String;
        for (NSString *blob in boundary) {
            if (!sources[blob]) probe.outputs.emplace_back().name = blob.UTF8String;
        }
        // A configuration may list only inputs of the segment: Espresso refuses the shape of any other blob.
        if (!probe.outputs.empty() && !probe.rebuild(name.UTF8String)) return nil;
        NSMutableDictionary *inputs = [NSMutableDictionary dictionary];
        for (NSString *blob in boundary) {
            if (sources[blob]) inputs[boundary[blob]] = sources[blob];
        }
        for (const auto &b : probe.outputs) {
            NSString *blob = @(b.name.c_str());
            NSMutableDictionary *dims = [layer_shapes[blob] mutableCopy];
            if (!dims) return nil;
            [dims addEntriesFromDictionary:@{@"w": @(b.w), @"h": @(b.h), @"k": @(b.c), @"n": @(b.n)}];
            inputs[boundary[blob]] = dims;
        }
        NSMutableDictionary *item = [cfg mutableCopy];
        item[@"input_shapes"] = inputs;
        result[name] = item;
    }
    return result;
}

static inline NSString *maybe_materialize_espresso_subnetwork(NSString *origNetPath, NSDictionary *netDict,
                                                              const EspressoSegmentSpec *seg,
                                                              std::vector<std::string> &outConfigs) {
    outConfigs = {""}; // Procedure zero selects the default network, including when named variants exist.
    if (!origNetPath || !netDict) return nil;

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

    // Transfers across engines acquire a suffix in the client key. Cut at
    // the original producer but keep the external symbol for binding.
    NSMutableDictionary<NSString *, NSString *> *boundary = [NSMutableDictionary dictionary];
    std::unordered_set<std::string> inSet;
    for (const auto &name : seg->inputs) {
        std::string blob = name;
        const auto suffix = name.rfind("_ctx_tx_default__");
        if (suffix != std::string::npos && !prodMap.count(name)) {
            const auto start = suffix + strlen("_ctx_tx_default__");
            if (start < name.size() && name.find_first_not_of("0123456789", start) == std::string::npos &&
                prodMap.count(name.substr(0, suffix))) blob.resize(suffix);
        }
        if (!inSet.insert(blob).second) return nil;
        boundary[@(blob.c_str())] = @(name.c_str());
    }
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
        if ([bot isKindOfClass:NSString.class] && bot.length) {
            NSMutableArray *bottoms = [NSMutableArray array];
            for (NSString *b in [bot componentsSeparatedByString:@","]) [bottoms addObject:boundary[b] ?: b];
            nl[@"bottom"] = [bottoms componentsJoinedByString:@","];
        }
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
    std::string sig = std::string([origNetPath UTF8String]) + "|cut3|seg=" + std::to_string(seg->segment) + "|in=";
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

    NSString *origShpPath = nil;
    if ([origNetPath hasSuffix:@".espresso.net"]) {
        origShpPath = [[origNetPath substringToIndex:origNetPath.length - 13] stringByAppendingString:@".espresso.shape"];
    }
    NSDictionary *layerShapes = nil;
    if (origShpPath && [fm fileExistsAtPath:origShpPath]) {
        layerShapes = read_espresso_json(origShpPath)[@"layer_shapes"];
        if ([layerShapes isKindOfClass:[NSDictionary class]]) {
            NSMutableDictionary *subLayerShapes = [NSMutableDictionary dictionary];
            for (const auto &bn : usedBlobs) {
                NSString *k = [NSString stringWithUTF8String:bn.c_str()];
                id v = layerShapes[k];
                if (v) subLayerShapes[boundary[k] ?: k] = v;
            }
            NSDictionary *subShp = @{@"layer_shapes": subLayerShapes};
            NSData *outShpJson = [NSJSONSerialization dataWithJSONObject:subShp options:0 error:nil];
            if (!outShpJson || ![outShpJson writeToFile:subShpPath atomically:YES]) return nil;
        }
    }
    if ([cfgs isKindOfClass:NSDictionary.class] && cfgs.count) {
        NSDictionary *projected = segment_configurations(origNetPath, cfgs, layerShapes, boundary);
        if (!projected) return nil;
        subNet[@"configurations"] = projected;
    }
    NSData *outNetJson = [NSJSONSerialization dataWithJSONObject:subNet options:NSJSONWritingSortedKeys error:nil];
    if (!outNetJson || ![outNetJson writeToFile:subNetPath atomically:YES]) return nil;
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
    if (seg && seg->combined) {
        ep->combined = seg->combined;
        seg = nullptr;
    }
    ep->orig_net_path = [netPath UTF8String];
    NSDictionary *net = read_espresso_json(netPath);
    if (espresso_uses_planar_video(net, seg)) {
        ep->fail_reason = "Espresso network exchanges two-plane video";
        return ep;
    }
    NSString *slicedPath = maybe_materialize_espresso_subnetwork(netPath, net, seg, ep->config_names);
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
    if (!ep->rebuild({})) return ep;
    for (size_t i = 0; i < ep->inputs.size(); ++i) {
        const auto &b = ep->inputs[i];
        const size_t channels = seg && i < seg->input_channels.size() ? seg->input_channels[i] : 0;
        ep->input_surfaces.push_back(espresso_surface(net, b.name, b.c, channels, false));
    }
    for (const auto &b : ep->outputs) ep->output_surfaces.push_back(espresso_surface(net, b.name, b.c, 0, true));
    return ep;
}

// Copy between the native buffer of a blob and a surface that is not in plain half precision planes.
template <bool to_surface>
static inline void copy_espresso_surface(uint8_t *bytes, size_t row, const EspressoSurface &s, const EspressoCpuPlan::BlobSpec &b) {
    const auto &e = *b.bound;
    auto *data = static_cast<float *>(e.data);
    const size_t sw = e.stride_width ?: 1, sh = e.stride_height ?: b.w * sw, sc = e.stride_channels ?: b.h * sh,
                 sn = e.stride_batch_number ?: b.c * sc;
    for (size_t n = 0; n < b.n; ++n) for (size_t c = 0; c < b.c; ++c) for (size_t h = 0; h < b.h; ++h) {
        float *line = data + n * sn + c * sc + h * sh;
        const size_t k = s.channel(c);
        uint8_t *out = bytes + ((n * (s.channels / s.interleave) + k / s.interleave) * b.h + h) * row;
        for (size_t w = 0; w < b.w; ++w) {
            float &v = line[w * sw];
            const size_t at = w * s.interleave + k % s.interleave;
            auto integer = [&](float low, float high) { return std::isnan(v) ? 0.f : std::clamp(nearbyintf(v * s.ratio), low, high); };
            if (s.type == EspressoSurface::Half) {
                auto &x = reinterpret_cast<__fp16 *>(out)[at];
                if (to_surface) x = v; else v = x;
            } else if (s.type == EspressoSurface::Unsigned) {
                if (to_surface) out[at] = uint8_t(integer(0, 255)); else v = out[at] / s.ratio * s.scale + s.bias[std::min<size_t>(c, 3)];
            } else {
                auto &x = reinterpret_cast<int8_t *>(out)[at];
                if (to_surface) x = int8_t(integer(-128, 127)); else v = x / s.ratio;
            }
        }
    }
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

static inline bool run_espresso_cpu_surface_ids(const std::shared_ptr<EspressoCpuPlan> &ep,
                                                const uint32_t *in_sids, size_t n_in,
                                                const uint32_t *out_sids, size_t n_out,
                                                const char **err_msg, uint32_t proc_index,
                                                RawOutputLayout *raw_layouts = nullptr) {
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

    // A surface capacity includes row padding and page rounding. It cannot
    // distinguish a portrait configuration from its landscape counterpart.
    if (proc_index >= ep->config_names.size()) {
        release_srfs();
        if (err_msg) *err_msg = "invalid Espresso procedure";
        return false;
    }
    auto *sp = ep->find_or_build_subplan(ep->config_names[proc_index]);
    if (!sp || !sp->plan) {
        release_srfs();
        if (err_msg) *err_msg = ep->fail_reason.c_str();
        return false;
    }

    auto fits = [](IOSurfaceRef s, size_t raw_size, const EspressoSurface &layout, const EspressoCpuPlan::BlobSpec &b) {
        const size_t elements = b.elms();
        if (!layout.plain()) {
            return b.c <= layout.channels && (s ? IOSurfaceGetAllocSize(s) : raw_size) >= layout.rows(b.h, b.n) * layout.row(b.w);
        }
        if (!s) return elements <= raw_size / 2;
        const bool fp32 = IOSurfaceGetPixelFormat(s) == 0x4C303066u ||
                          (!IOSurfaceGetPixelFormat(s) && IOSurfaceGetBytesPerElement(s) == 4);
        return elements <= IOSurfaceGetAllocSize(s) / (fp32 ? 4 : 2);
    };
    for (size_t i = 0; i < n_in + n_out; ++i) {
        const bool valid = i < n_in ? fits(in_srfs[i], in_raws[i].size(), ep->input_surfaces[i], sp->inputs[i])
                                    : fits(out_srfs[i - n_in], out_caps[i - n_in], ep->output_surfaces[i - n_in], sp->outputs[i - n_in]);
        if (!valid) {
            release_srfs();
            if (err_msg) *err_msg = "short Espresso surface";
            return false;
        }
    }
    for (size_t i = 0u; i < n_in; ++i) {
        const auto &layout = ep->input_surfaces[i];
        if (!layout.plain()) {
            const size_t row = layout.row(sp->inputs[i].w);
            if (in_srfs[i]) IOSurfaceLock(in_srfs[i], kIOSurfaceLockReadOnly, nullptr);
            auto *bytes = in_srfs[i] ? static_cast<uint8_t *>(IOSurfaceGetBaseAddress(in_srfs[i])) : in_raws[i].data();
            copy_espresso_surface<false>(bytes, row, layout, sp->inputs[i]);
            if (in_srfs[i]) IOSurfaceUnlock(in_srfs[i], kIOSurfaceLockReadOnly, nullptr);
        } else if (in_srfs[i]) {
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
        const auto &layout = ep->output_surfaces[j];
        if (!layout.plain()) {
            const auto &b = sp->outputs[j];
            const size_t row = layout.row(b.w), rows = layout.rows(b.h, b.n);
            bool written = true;
            if (out_srfs[j]) {
                IOSurfaceLock(out_srfs[j], 0, nullptr);
                copy_espresso_surface<true>(static_cast<uint8_t *>(IOSurfaceGetBaseAddress(out_srfs[j])), row, layout, b);
                IOSurfaceUnlock(out_srfs[j], 0, nullptr);
            } else {
                std::vector<uint8_t> bytes(rows * row);
                copy_espresso_surface<true>(bytes.data(), row, layout, b);
                written = dsp_write_iosurface_bytes(out_sids[j], bytes.data(), bytes.size());
            }
            if (!written) {
                release_srfs();
                if (err_msg) *err_msg = "espresso cpu cross-process output IOSurface write failed";
                return false;
            }
            if (raw_layouts) raw_layouts[j] = {row / 2u, rows, rows * row};
        } else if (out_srfs[j]) {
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
