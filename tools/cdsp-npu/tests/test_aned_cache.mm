/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Offline only. run-aned-cache.sh redirects the daemon paths and disables DSP preparation.
#ifndef X1E_ANED_OFFLINE
#error Use run-aned-cache.sh
#endif
#ifdef X1E_ANED_MOCK_SURFACES
#include <dlfcn.h>
#import <IOSurface/IOSurface.h>
#include <vector>
#include <cassert>

// Only the byte-transfer stubs can look up the test surfaces. The backend
// adapter sees exactly the capacity and raw bytes exposed by the DSP API.
static IOSurfaceRef offline_lookup(uint32_t) { return nullptr; }
// ANED_4K: the machine under test rounds an allocation up to its own, smaller page.
static size_t offline_size(IOSurfaceRef s) {
    if (!getenv("ANED_4K")) return IOSurfaceGetAllocSize(s);
    const size_t size = (IOSurfaceGetBytesPerRow(s) * IOSurfaceGetHeight(s) + 4095) & ~size_t(4095);
    assert(size <= IOSurfaceGetAllocSize(s));
    return size;
}
static bool offline_query(uint32_t id, size_t &capacity) {
    auto s = IOSurfaceLookup(id);
    if (!s) return false;
    capacity = offline_size(s);
    CFRelease(s);
    return true;
}
static bool offline_read(uint32_t id, std::vector<uint8_t> &bytes) {
    auto s = IOSurfaceLookup(id);
    if (!s) return false;
    assert(!IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr));
    auto base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(s));
    bytes.assign(base, base + offline_size(s));
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
    CFRelease(s);
    return true;
}
static bool offline_write(uint32_t id, const uint8_t *bytes, size_t n, size_t *capacity = nullptr) {
    auto s = IOSurfaceLookup(id);
    if (!s) return false;
    if (capacity) *capacity = offline_size(s);
    assert(n <= offline_size(s) && !IOSurfaceLock(s, 0, nullptr));
    memcpy(IOSurfaceGetBaseAddress(s), bytes, n);
    IOSurfaceUnlock(s, 0, nullptr);
    CFRelease(s);
    return true;
}
#endif
#define main aned_main
#include "../ane_system/x1e_aned.mm"
#undef main
#include <cassert>

@interface TestModel : NSObject
@property(nonatomic, strong) NSURL *modelURL;
@property(nonatomic, strong) NSURL *sourceURL;
@property(nonatomic, copy) NSString *key;
@property(nonatomic, copy) NSString *cacheURLIdentifier;
@property(nonatomic) uint64_t programHandle;
@end
@implementation TestModel
@end

using Blob = x1e_ane::EspressoCpuPlan::BlobSpec;
using Bytes = std::vector<uint8_t>;

static TestModel *model_for(const char *path) {
    TestModel *model = [TestModel new];
    model.modelURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    return model;
}

static void clear_memory() {
    std::lock_guard<std::mutex> lk(g_cache().mu);
    g_cache().byId.clear();
    g_cache().byUrlSeg.clear();
}

static float sample(size_t i) {
    return float(int((37 * i + 19) % 251) - 125) / 128.f;
}

// Fill the native Espresso buffers directly. No IOSurface conversion in this reference.
static Bytes native_buffer(const Blob &b, bool input) {
    const auto &buf = *b.bound;
    const size_t sw = buf.stride_width ?: 1;
    const size_t sh = buf.stride_height ?: b.w * sw;
    const size_t sc = buf.stride_channels ?: b.h * sh;
    const size_t sn = buf.stride_batch_number ?: b.c * sc;
    Bytes result(b.elms() * sizeof(float));
    for (size_t i = 0; i < b.elms(); ++i) {
        const size_t offset = (i % b.w) * sw + (i / b.w % b.h) * sh +
                              (i / b.w / b.h % b.c) * sc + (i / b.w / b.h / b.c) * sn;
        float &v = static_cast<float *>(buf.data)[offset];
        if (input) v = sample(i);
        else memcpy(result.data() + i * sizeof(float), &v, sizeof(float));
    }
    return result;
}

static IOSurfaceRef make_surface(const Blob &b, bool input) {
    const size_t rows = b.elms() / b.w;
    const size_t element = getenv("ANED_KEYS") ? 2 : 4;
    const size_t pitch = element == 2 ? (2 * b.w + 63) & ~size_t(63) : 4 * b.w;
    NSDictionary *attrs = @{(id)kIOSurfaceWidth: @(b.w), (id)kIOSurfaceHeight: @(rows),
                            (id)kIOSurfaceBytesPerElement: @(element), (id)kIOSurfaceBytesPerRow: @(pitch)};
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    assert(s && IOSurfaceGetBytesPerRow(s) == pitch);
    IOSurfaceLock(s, 0, nullptr);
    auto *ptr = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(s));
    for (size_t i = 0; i < b.elms(); ++i) {
        const float value = input ? sample(i) : NAN;
        if (element == 2) reinterpret_cast<__fp16 *>(ptr + i / b.w * pitch)[i % b.w] = value;
        else reinterpret_cast<float *>(ptr)[i] = value;
    }
    IOSurfaceUnlock(s, 0, nullptr);
    IOSurfaceRef check = IOSurfaceLookup(IOSurfaceGetID(s));
    assert(check);
    CFRelease(check);
    return s;
}

static void load_handle(TestModel *model) {
    [[X1EAneDaemonServer new] loadModel:model sandboxExtension:nil options:nil qos:0
        withReply:^(BOOL ok, NSDictionary *attrs, uint64_t handle, uint64_t, int8_t, uint32_t ni, uint32_t no,
                    NSString *cid, NSError *) {
            assert(ok && handle && [cid isEqual:model.cacheURLIdentifier]);
            assert([attrs[@"ANEFModelNumInputs"] unsignedIntValue] == ni);
            assert([attrs[@"ANEFModelNumOutputs"] unsignedIntValue] == no);
            model.programHandle = handle;
        }];
}

// syncFrameDone consumes 64-bit identifiers. FrameDone combines two pairs
// in opposite orders and reserves error 1 for an overflow report.
static void check_callbacks(X1ECdspAneReq &req, bool ok) {
    uint64_t handle = 0;
    memcpy(&handle, req.structIn, 8);
    const uint64_t transaction = 0x12345678abcdef01ULL;
    memcpy(req.structIn + 8, &transaction, 8);
    for (bool sync : {false, true}) {
        req.scalarInCnt = 1;
        req.scalarIn[0] = sync;
        req.isAsync = !sync;
        X1ECdspAneResp resp{};
        handle_ane_send_request(req, resp);
        assert(!resp.kr && resp.structOutSz == 64 && resp.sendAsync == !sync);
        uint64_t cb[8];
        memcpy(cb, resp.structOut, sizeof(cb));
        assert(cb[0] == transaction && cb[1] == handle);
        assert(!cb[2] && !cb[3] && !cb[6] && !cb[7]);
        assert((cb[4] == 0) == ok && cb[5] == (ok ? 4 : 0));
        if (sync) continue;
        const auto *r = resp.asyncRefs;
        assert(resp.asyncRefCnt == 13 && (resp.asyncStatus == 0) == ok);
        assert((r[0] == 0) == ok && r[0] != 1 && r[7] == (ok ? 4 : 0));
        assert(r[1] == uint32_t(transaction) && r[2] == transaction >> 32);
        assert(r[3] == handle >> 32 && r[4] == uint32_t(handle));
        for (int i : {5, 6, 8, 9, 10, 11, 12}) assert(r[i] == 0);
    }
}

template <class Plan>
static std::vector<Bytes> evaluate(TestModel *model, const Plan &ep, uint32_t index = 0) {
    X1ECdspAneReq req{};
    req.structInSz = 3152;
    req.structOutCap = 64;
    uint64_t handle = model.programHandle;
    uint32_t ni = ep.inputs.size(), no = ep.outputs.size();
    memcpy(req.structIn + 0x01c, &index, 4);
    memcpy(req.structIn, &handle, 8);
    memcpy(req.structIn + 0x020, &ni, 4);
    memcpy(req.structIn + 0x81c, &no, 4);
    std::vector<IOSurfaceRef> surfaces;
    for (uint32_t i = 0; i < ni + no; ++i) {
        const bool input = i < ni;
        const uint32_t slot = input ? ni - i - 1 : no + ni - i - 1;
        auto s = make_surface(input ? ep.inputs[slot] : ep.outputs[slot], input);
        surfaces.push_back(s);
        uint32_t sid = IOSurfaceGetID(s);
        memcpy(req.structIn + 0x024 + 4 * i, &sid, 4);
        memcpy(req.structIn + 0x420 + 4 * i, &slot, 4);
    }
    check_callbacks(req, true);
    std::vector<Bytes> result;
    for (uint32_t j = 0; j < no; ++j) {
        auto s = surfaces[ni + no - 1 - j];
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr);
        auto p = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(s));
        const auto &b = ep.outputs[j];
        if (IOSurfaceGetBytesPerElement(s) == 2) {
            auto &out = result.emplace_back(b.elms() * sizeof(float));
            for (size_t i = 0; i < b.elms(); ++i) {
                auto *row = reinterpret_cast<__fp16 *>(p + i / b.w * IOSurfaceGetBytesPerRow(s));
                reinterpret_cast<float *>(out.data())[i] = row[i % b.w];
            }
        } else result.emplace_back(p, p + b.elms() * sizeof(float));
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
    }
    for (auto s : surfaces) CFRelease(s);
    [[X1EAneDaemonServer new] unloadModel:model options:nil qos:0 withReply:nil];
    return result;
}

// A capture is a local plist with the source path and the original client
// key. Never store one in the repository. Use independent native buffers for
// the reference and force the loaded plan to recover from idle eviction.
static void replay_configurations(TestModel *m, TestModel *byId, DaemonProgram &loaded) {
    auto reference = compile_source(m.modelURL, espresso_key(m));
    auto &ep = *reference->esp_plan;
    auto attrs = build_model_attributes(byId, loaded);
    NSDictionary *ids = attrs[@"ANEFModelDescription"][@"kANEFModelProcedureNameToIDMapKey"];
    assert(ids.count == ep.config_names.size() && [attrs[@"NetworkStatusList"] count] == ids.count);
    loaded.esp_plan->evict_idle_plans();
    for (uint32_t i = 0; i < ep.config_names.size(); ++i) {
        if (i) load_handle(byId);
        const auto &name = ep.config_names[i];
        // The client asks for the shapes of the network itself as "default".
        const bool unnamed = !i && ep.config_names.size() > 1;
        NSString *symbol = [NSString stringWithFormat:@"%d@%s", ep.segment, unnamed ? "default" : name.c_str()];
        assert([ids[symbol] isEqual:@(i)]);
        auto *sp = ep.find_or_build_subplan(name);
        assert(sp);
        for (const auto &b : sp->inputs) native_buffer(b, true);
        assert(!x1e_ane::g_espresso_cpu_api().plan_execute_sync(sp->plan));
        std::vector<Bytes> expected;
        std::vector<x1e_ane::CompareTensorSpec> specs;
        for (const auto &b : sp->outputs) {
            auto &buf = expected.emplace_back(native_buffer(b, false));
            auto values = reinterpret_cast<float *>(buf.data());
            for (size_t k = 0; k < b.elms(); ++k) values[k] = (__fp16)values[k];
            specs.push_back({uint32_t(b.elms()), 0, 0, true});
        }
        if (reference->esp_dyn && reference->esp_dyn->has_configurations) {
            std::string err;
            int slot = x1e_ane::ensure_espresso_proc(reference->esp_dyn, *reference->npu_plan, i, err);
            assert(slot >= 0);
            const auto &np = reference->npu_plan->procs[slot];
            assert(np.inputs.size() == sp->inputs.size() && np.outputs.size() == sp->outputs.size());
            for (size_t j = 0; j < np.outputs.size(); ++j) {
                const auto &b = sp->outputs[j];
                const auto &shape = np.outputs[j].shape;
                assert(shape.size() == 4 && shape[0] == b.n && shape[1] == b.c && shape[2] == b.h && shape[3] == b.w);
            }
        }
        auto actual = evaluate(byId, *sp, i);
        auto cmp = x1e_ane::compare_surface_bytes_strict(actual, expected, specs);
        printf("segment=%d cfg=%u first=%zux%zu io=%zu+%zu cos=%.9f max=%.8g ok=%d\n",
               ep.segment, i, sp->inputs[0].w, sp->inputs[0].h, sp->inputs.size(), sp->outputs.size(),
               cmp.min_cos, cmp.worst_max_abs, cmp.ok);
        assert(cmp.ok);
    }
}

static void regression(TestModel *model) {
    clear_memory();
    [[X1EAneDaemonServer new] compileModel:model sandboxExtension:nil options:nil qos:0
        withReply:^(BOOL ok, NSDictionary *attrs, NSString *cid, NSError *) {
            assert(ok && attrs && cid.length);
            model.cacheURLIdentifier = cid;
        }];
    auto first = load_or_compile_model(model, nil, false);
    assert(program_is_ready(first) && first->esp_plan && first->esp_plan->ready);
    assert(load_or_compile_model(model, nil, false) == first);
    if (!x1e_ane::graph_io_fits(first->esp_plan->inputs.size(), first->esp_plan->outputs.size())) {
        assert(first->mode == BackendMode::EspressoCpu && !first->npu_plan);
    }
    const std::string hash = first->model_hash;
    const auto mode = first->mode;
    auto &plan = *first->esp_plan->shape_cache.front();
    for (const auto &b : plan.inputs) native_buffer(b, true);
    assert(x1e_ane::g_espresso_cpu_api().plan_execute_sync(plan.plan) == 0);
    std::vector<Bytes> expected;
    std::vector<x1e_ane::CompareTensorSpec> specs;
    for (const auto &b : plan.outputs) {
        expected.push_back(native_buffer(b, false));
        specs.push_back({uint32_t(b.elms()), 0, 0, true});
    }
    model.cacheURLIdentifier = [NSString stringWithUTF8String:first->cache_id.c_str()];
    const bool dynamic = first->esp_dyn && first->esp_dyn->has_configurations;
    const int segment = first->esp_plan->segment;
    const auto configs = first->esp_plan->config_names;
    const auto name = model.modelURL.lastPathComponent;
    first.reset();
    clear_memory();
    TestModel *byId = [TestModel new];
    byId.cacheURLIdentifier = model.cacheURLIdentifier;
    auto restored = lookup_cached_program(byId, true);
    assert(program_is_ready(restored) && restored->mode == mode && restored->model_hash == hash);
    assert(restored->esp_plan && restored->esp_plan->segment == segment && restored->esp_plan->config_names == configs);
    assert(dynamic == bool(restored->esp_dyn && restored->esp_dyn->has_configurations));
    assert(load_or_compile_model(model, nil, false) == restored);
    restored.reset();
    clear_memory();
    load_handle(byId);
    auto loaded = g_programs().map.at(byId.programHandle);
    assert(loaded->model_hash == hash && loaded->mode == BackendMode::EspressoCpu);
    if (getenv("ANED_KEYS")) return replay_configurations(model, byId, *loaded);
    auto actual = evaluate(byId, *loaded->esp_plan);
    auto cmp = x1e_ane::compare_surface_bytes_strict(actual, expected, specs);
    printf("%s seg=%d %s %s dyn=%d io=%zu+%zu cos=%.9f max=%.8g rel=%.8g ok=%d %s\n",
           name.UTF8String, segment, hash.c_str(), backend_mode_name(mode), dynamic, loaded->esp_plan->inputs.size(),
           specs.size(), cmp.min_cos, cmp.worst_max_abs, cmp.worst_rel_l2, cmp.ok, cmp.note.c_str());
    assert(cmp.ok);
}

static void test_segment(const char *path) {
    TestModel *m = model_for(path);
    auto ep = x1e_ane::compile_espresso_cpu_from_url(m.modelURL);
    assert(ep && ep->ready && ep->inputs.size() == 1 && ep->outputs.size() > 1);
    NSString *inName = [NSString stringWithUTF8String:ep->inputs.front().name.c_str()];
    NSString *outName = [NSString stringWithUTF8String:ep->outputs.front().name.c_str()];
    NSDictionary *spec = @{@"isegment": @7, @"inputs": @{inName:@{}}, @"outputs": @{outName:@{}}};
    NSData *key = [NSJSONSerialization dataWithJSONObject:spec options:0 error:nil];
    m.key = [[NSString alloc] initWithData:key encoding:NSUTF8StringEncoding];
    regression(m);
    auto full = load_or_compile_model(model_for(path), nil, false);
    assert(full->esp_plan->outputs.size() == ep->outputs.size());
    assert(full->cache_id != m.cacheURLIdentifier.UTF8String);
    NSString *recordPath = cache_record_path(m.cacheURLIdentifier.UTF8String);
    NSMutableDictionary *record = [read_cache_record(m.cacheURLIdentifier.UTF8String) mutableCopy];
    record[@"segment"] = @"";
    assert([record writeToFile:recordPath atomically:YES]);
    clear_memory();
    NSString *origKey = m.key;
    m.key = nil;
    assert(!program_is_ready(load_or_compile_model(m, nil, true)));
    assert(!program_is_ready(load_or_compile_model(m, nil, true)));
    m.key = origKey;
    assert(load_or_compile_model(m, nil, false)->esp_plan->segment == 7);
    m.key = @"{\"isegment\":7}";
    assert(!program_is_ready(load_or_compile_model(m, nil, false)));
    printf("segment and whole network isolated\n");
}

static void test_mil() {
    NSString *path = [NSString stringWithFormat:@"%s/tiny.mil", kCacheDirPath];
    NSString *source = @"func main(tensor<fp16, [1, 1, 1, 8]> x) { tensor<fp16, [1, 1, 1, 8]> y = relu(x=x); } -> (y);";
    assert([source writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    auto m = model_for(path.UTF8String);
    auto first = load_or_compile_model(m, nil, false);
    assert(program_is_ready(first) && has_mil_reference(first->cpu_plan));
    m.cacheURLIdentifier = [NSString stringWithUTF8String:first->cache_id.c_str()];
    clear_memory();
    auto loaded = load_or_compile_model(m, nil, true);
    assert(loaded->model_hash == first->model_hash && loaded->mode == BackendMode::CpuMil);
    assert(load_or_compile_model(m, nil, true) == loaded);
    // After a compiler update the stored hash no longer matches and the client only sends its old identifier.
    NSString *recordPath = cache_record_path(first->cache_id);
    NSMutableDictionary *record = [read_cache_record(first->cache_id) mutableCopy];
    record[@"hash"] = @"x1e_0123456789abcdef";
    assert([record writeToFile:recordPath atomically:YES]);
    TestModel *byId = [TestModel new];
    byId.cacheURLIdentifier = m.cacheURLIdentifier;
    clear_memory();
    auto updated = load_or_compile_model(byId, nil, true);
    assert(program_is_ready(updated) && updated->cache_id == first->cache_id && updated->model_hash == first->model_hash);
    assert([read_cache_record(first->cache_id)[@"hash"] isEqual:@(first->model_hash.c_str())]);
    NSString *outside = [@(kCacheDirPath).stringByDeletingLastPathComponent stringByAppendingPathComponent:@"outside.mil"];
    assert([source writeToFile:outside atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    record[@"source"] = outside;
    assert([record writeToFile:recordPath atomically:YES]);
    clear_memory();
    auto stale = load_or_compile_model(byId, nil, true);
    assert(!program_is_ready(stale) && stale->fail_reason == "stale model cache");
    record[@"source"] = path;
    record[@"hash"] = @(first->model_hash.c_str());
    assert([record writeToFile:recordPath atomically:YES]);
    clear_memory();
    puts("compiler update keeps snapshots loadable, foreign sources stay stale");
    NSString *bad = [source stringByReplacingOccurrencesOfString:@"relu" withString:@"unimplemented_op"];
    assert([bad writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    m.sourceURL = [NSURL fileURLWithPath:@(kCacheDirPath)];
    auto failed = load_or_compile_model(m, nil, false);
    assert(!program_is_ready(failed));
    assert(failed->fail_reason.find("NPU=") == 0 && failed->fail_reason.find(" CPU=") != std::string::npos);
    assert(failed->fail_reason.find("unimplemented_op") != std::string::npos);
    printf("MIL cold restore, DSP fallback, hot reuse and unsupported op rejection passed\n");
}

static void test_legacy(const char *path) {
    clear_memory();
    auto model = model_for(path);
    model.cacheURLIdentifier = @"old";
    NSString *base = [NSString stringWithFormat:@"%s/old", kCacheDirPath];
    assert([model.modelURL.path writeToFile:[base stringByAppendingString:@".url"] atomically:YES
                                    encoding:NSUTF8StringEncoding error:nil]);
    assert(!cache_exists_for_id("old"));
    assert(!program_is_ready(load_or_compile_model(model, nil, true)));
    auto old = load_or_compile_model(model, nil, false);
    assert(old->esp_plan && cache_exists_for_id("old"));
    remove_cached_id("old");
    assert(!cache_exists_for_id("old") && g_cache().byUrlSeg.empty());
    auto fake = std::make_shared<DaemonProgram>();
    fake->url_str = path;
    fake->npu_plan = std::make_shared<x1e_ane::CompiledModelPlan>();
    fake->npu_plan->supported = true;
    for (auto mode : {BackendMode::DualProbe, BackendMode::NpuOnly, BackendMode::CpuMil, BackendMode::EspressoCpu}) {
        fake->mode = mode;
        assert(!program_is_ready(fake));
    }
    select_mode_from_gate(fake, true);
    assert(fake->mode == BackendMode::Unavailable);
    assert(x1e_ane::graph_io_fits(1,12) && !x1e_ane::graph_io_fits(1,13));
    uint32_t ids[] = {3,5,7}, duplicate[] = {1,1,2}, ordered[3] = {};
    assert(!order_surfaces(ids, duplicate, 3, ordered));
    uint32_t follow[] = {4,2,3}, seq[3] = {}, swapped[] = {2,0,1}, own[3] = {}, gap[] = {2,3,5}, bad[3] = {};
    assert(order_surfaces(ids, follow, 3, seq, 2) && seq[0] == 5 && seq[1] == 7 && seq[2] == 3);
    assert(order_surfaces(ids, swapped, 3, own, 2) && own[0] == 5 && own[1] == 7 && own[2] == 3);
    assert(!order_surfaces(ids, gap, 3, bad, 2));
    printf("legacy, invalid fallback, symbol and argument limits passed\n");
}

static void check_indices() {
    auto &cache = g_cache();
    std::lock_guard<std::mutex> lk(cache.mu);
    trim_cache_locked();
    assert(cache.byId.size() <= CacheRegistry::kMaxCacheEntries);
    for (const auto &kv : cache.byId) {
        assert(cache.byUrlSeg.count(url_segment_index(kv.second.request_path, kv.second.seg_key)));
    }
    for (const auto &kv : cache.byUrlSeg) {
        const auto &entry = cache.byId.at(kv.second);
        assert(kv.first == url_segment_index(entry.request_path, entry.seg_key));
    }
}

static void stress(const char *path) {
    std::vector<std::thread> workers;
    for (int tid = 0; tid < 4; ++tid) {
        workers.emplace_back([=]() {
            for (int i = 0; i < 24; ++i) @autoreleasepool {
                TestModel *model = model_for(path);
                model.cacheURLIdentifier = i % 2 ? @"shared" : [NSString stringWithFormat:@"test-%d-%d", tid, i];
                auto prog = load_or_compile_model(model, nil, false);
                load_handle(model);
                if (i % 7 == 0) remove_cached_id(prog->cache_id);
                evaluate(model, *prog->esp_plan);
            }
        });
    }
    for (auto &worker : workers) worker.join();
    check_indices();
    assert(g_programs().map.empty());
    printf("4 workers, 96 load/evaluate/unload cycles, cache=%zu\n", g_cache().byId.size());
}

static void memory_sample(int count) {
    struct rusage_info_v4 ri{};
    assert(proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0);
    printf("compiled=%d cache=%zu rss=%.1f footprint=%.1f peak=%.1f MiB\n", count, g_cache().byId.size(),
           ri.ri_resident_size / 1048576., ri.ri_phys_footprint / 1048576., ri.ri_lifetime_max_phys_footprint / 1048576.);
}

static void memory_test(int count, char **paths) {
    memory_sample(0);
    for (int i = 0; i < 30; ++i) {
        @autoreleasepool {
            auto model = model_for(paths[i % count]);
            model.cacheURLIdentifier = [NSString stringWithFormat:@"memory-%d", i];
            auto p = load_or_compile_model(model, nil, false);
            assert(program_is_ready(p));
            if (i == 0) {
                for (int j = 0; j < 50; ++j) assert(load_or_compile_model(model, nil, true) == p);
            }
        }
        if ((i + 1) % 3 == 0) memory_sample(i + 1);
    }
    check_indices();
    assert(!g_cache().byId.count("memory-0"));
    TestModel *model = [TestModel new];
    model.cacheURLIdentifier = @"memory-0";
    assert(program_is_ready(load_or_compile_model(model, nil, true)));
    check_indices();
    puts("50 hot loads reused one program, evicted ID restored");
}

static std::vector<Bytes> bnns_request(TestModel *model, const x1e_ane::bnns_mil::Procedure &proc, uint32_t index) {
    X1ECdspAneReq req{};
    X1ECdspAneResp resp{};
    req.structInSz = 3152;
    req.structOutCap = 64;
    req.isAsync = 1;
    uint64_t handle = model.programHandle;
    uint32_t ni = proc.inputs, no = proc.outputs;
    memcpy(req.structIn, &handle, 8);
    memcpy(req.structIn + 0x01c, &index, 4);
    memcpy(req.structIn + 0x020, &ni, 4);
    memcpy(req.structIn + 0x81c, &no, 4);
    std::vector<IOSurfaceRef> surfaces(ni + no);
    for (uint32_t i = 0; i < ni + no; i++) {
        bool input = i < ni;
        uint32_t slot = input ? ni - 1 - i : ni + no - 1 - i;
        size_t pos = input ? no + slot : slot;
        auto &arg = proc.args[pos];
        slot = arg.symbol;
        size_t width = x1e_ane::bnns_mil::element_bytes(arg.tensor.data_type);
        NSDictionary *attrs = @{(id)kIOSurfaceAllocSize:@(arg.bytes)};
        if (!input && !arg.tensor_buffer && arg.tensor.rank >= 2 && getenv("ANED_PADDED")) {
            size_t cols = arg.tensor.shape[arg.tensor.rank - 1];
            size_t rows = arg.bytes / (width * cols);
            size_t pitch = (width * cols + 63) & ~size_t(63);
            attrs = @{(id)kIOSurfaceWidth:@(cols), (id)kIOSurfaceHeight:@(rows),
                      (id)kIOSurfaceBytesPerElement:@(width), (id)kIOSurfaceBytesPerRow:@(pitch)};
        }
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
        assert(s && IOSurfaceGetAllocSize(s) >= arg.bytes);
        surfaces[pos] = s;
        IOSurfaceLock(s, 0, nullptr);
        void *data = IOSurfaceGetBaseAddress(s);
        assert(width == 2 || width == 4);
        for (size_t j = 0; j < arg.bytes / width; j++) {
            float value = input ? float(int((37 * j + 19 + slot * 23) % 251) - 125) / 128.f : NAN;
            if (width == 4) static_cast<float *>(data)[j] = value;
            else static_cast<__fp16 *>(data)[j] = value;
        }
        IOSurfaceUnlock(s, 0, nullptr);
        uint32_t sid = IOSurfaceGetID(s);
        if (!input) slot += ni; // Also exercise indices continuing after inputs.
        memcpy(req.structIn + 0x024 + 4 * i, &sid, 4);
        memcpy(req.structIn + 0x420 + 4 * i, &slot, 4);
    }
    handle_ane_send_request(req, resp);
    assert(!resp.kr && resp.sendAsync && !resp.asyncStatus && resp.asyncRefs[7] == 4);
    std::vector<Bytes> output;
    for (uint32_t i = 0; i < no; i++) {
        auto s = surfaces[i];
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr);
        auto p = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(s));
        auto &arg = proc.args[i];
        size_t pitch = IOSurfaceGetBytesPerRow(s);
        if (!arg.tensor_buffer && IOSurfaceGetHeight(s) > 1 && pitch) {
            size_t row = IOSurfaceGetWidth(s) * IOSurfaceGetBytesPerElement(s);
            auto &dense = output.emplace_back(arg.bytes);
            for (size_t j = 0; j < arg.bytes / row; ++j) memcpy(dense.data() + j * row, p + j * pitch, row);
        } else {
            output.emplace_back(p, p + arg.bytes);
        }
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
    }
    for (auto s : surfaces) CFRelease(s);
    return output;
}

static void test_bnns_layouts() {
    using namespace x1e_ane::bnns_mil;
    NSString *path = [@(kCacheDirPath) stringByAppendingPathComponent:@"square.mil"];
    NSString *mil = @"program(1.3) { func main<ios18>(tensor<fp16, [128, 33]> x) { "
                     "tensor<fp16, [128, 33]> y = square(x = x)[name = string(\"y\")]; } -> (y); }";
    assert([mil writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    auto p = compile_source([NSURL fileURLWithPath:path], "");
    assert(p->bnns);
    const auto &source = *p->bnns->source;
    const char *error = nullptr;
    auto graph = graphs().acquire(source, error);
    assert(graph);
    size_t bytes = graph->value.size;
    GraphCache one(bytes);
    auto pinned = one.acquire(source, error);
    auto other = source;
    other.digest += "-second";
    auto spill = one.acquire(other, error);
    assert(pinned && spill && !one.reclaim(std::chrono::seconds(0)));
    std::weak_ptr<Graph> weak = spill;
    spill.reset();
    assert(weak.expired() && one.acquire(source, error) == pinned);
    pinned.reset();
    assert(one.reclaim(std::chrono::seconds(0)) == bytes);
    GraphCache small(bytes - 1);
    spill = small.acquire(source, error);
    assert(spill);
    weak = spill;
    spill.reset();
    assert(weak.expired());
    graph.reset();
    graphs().reclaim(std::chrono::seconds(0));
    puts("BNNS busy cache and oversized transient graph passed");

#ifdef X1E_ANED_MOCK_SURFACES
    constexpr size_t pitch = 128;
#else
    constexpr size_t pitch = 192;
#endif
    NSDictionary *attrs = @{(id)kIOSurfaceWidth:@33, (id)kIOSurfaceHeight:@128,
                            (id)kIOSurfaceBytesPerElement:@2, (id)kIOSurfaceBytesPerRow:@(pitch)};
    auto input = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    auto output = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    assert(input && output);
    uint32_t in = IOSurfaceGetID(input), out = IOSurfaceGetID(output);
    IOSurfaceLock(input, 0, nullptr);
    auto src = static_cast<__fp16 *>(IOSurfaceGetBaseAddress(input));
    for (size_t y = 0; y < 128; ++y) {
        for (size_t x = 0; x < 33; ++x) src[y * pitch / 2 + x] = (x + y) % 17;
    }
    IOSurfaceUnlock(input, 0, nullptr);
    std::vector<size_t> pitches;
    error = run(*p->bnns, 0, &in, 1, &out, 1, &pitches);
    if (error) puts(error);
    assert(!error && pitches.at(0) == pitch);
    IOSurfaceLock(output, kIOSurfaceLockReadOnly, nullptr);
    auto dst = static_cast<const __fp16 *>(IOSurfaceGetBaseAddress(output));
    for (size_t y = 0; y < 128; ++y) {
        for (size_t x = 0; x < 33; ++x) {
            float v = (x + y) % 17;
            assert(dst[y * pitch / 2 + x] == v * v);
        }
    }
    IOSurfaceUnlock(output, kIOSurfaceLockReadOnly, nullptr);
    CFRelease(input);
    CFRelease(output);
    printf("BNNS square 128x33 row=66 pitch=%zu passed\n", pitch);

    attrs = @{(id)kIOSurfaceWidth:@17, (id)kIOSurfaceHeight:@128, (id)kIOSurfacePixelFormat:@(0x42475241u),
              (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@128};
    auto pixel = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    assert(pixel);
    IOSurfaceLock(pixel, 0, nullptr);
    auto base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(pixel));
    for (size_t y = 0; y < 128; ++y) {
        for (size_t i = 0; i < 68; ++i) base[y * 128 + i] = y + i;
    }
    IOSurfaceUnlock(pixel, 0, nullptr);
    Surface surface;
    Argument arg;
    arg.bgra = true;
    arg.tensor.shape[1] = 128;
    arg.tensor.shape[2] = 17;
    arg.bytes = 128 * 68;
    assert(surface.prepare(IOSurfaceGetID(pixel), arg, true));
    for (size_t c = 0; c < 4; ++c)
        for (size_t y = 0; y < 128; ++y)
            for (size_t x = 0; x < 17; ++x)
                assert(surface.data[(c * 128 + y) * 17 + x] == y + 4 * x + c);
    assert(!bgra_pitch(4, 17, 4096));
    CFRelease(pixel);
    graphs().reclaim(std::chrono::seconds(0));
    puts("BNNS BGRA pitch, channel planes and ambiguous rejection passed");
}

static void test_bnns(const char *source) {
    using namespace x1e_ane::bnns_mil;
    NSString *dir = [@(kCacheDirPath) stringByAppendingPathComponent:@"e5bundle/ane_mil_model"];
    NSFileManager *fm = NSFileManager.defaultManager;
    assert([fm createDirectoryAtPath:dir.stringByDeletingLastPathComponent withIntermediateDirectories:YES
                         attributes:nil error:nil]);
    assert([fm copyItemAtPath:@(source) toPath:dir error:nil]);
    auto m = model_for(dir.UTF8String);
    auto server = [X1EAneDaemonServer new];
    [server compileModel:m sandboxExtension:nil options:nil qos:0
        withReply:^(BOOL ok, NSDictionary *attrs, NSString *cid, NSError *error) {
            printf("compile=%d cid=%d code=%ld\n", ok, cid.length > 0, (long)error.code);
            assert(ok && attrs && cid.length);
            m.cacheURLIdentifier = cid;
        }];
    assert([fm removeItemAtPath:dir error:nil]);
    m.modelURL = nil;
    std::vector<Bytes> first;
    uint32_t index = getenv("ANED_PROC") ? atoi(getenv("ANED_PROC")) : 0;
    for (unsigned round = 0; round < 3; round++) @autoreleasepool {
        load_handle(m);
        auto p = g_programs().map.at(m.programHandle);
        assert(p->bnns && p->cache_id == m.cacheURLIdentifier.UTF8String);
        for (int i = 0; i < 10; i++) assert(load_or_compile_model(m, nil, true) == p);
        auto &proc = p->bnns->procedures.at(index);
        printf("round=%u procedures=%zu index=%u io=%zu+%zu sizes", round, p->bnns->procedures.size(),
               index, proc.inputs, proc.outputs);
        for (auto &arg : proc.args) printf(" %zu", arg.bytes);
        puts("");
        auto result = bnns_request(m, proc, index);
        if (round) assert(result == first);
        else first = result;
        if (round == 0 && getenv("ANED_REFERENCE")) {
            std::vector<Bytes> expected;
            for (size_t j = 0; j < proc.outputs; j++) {
                NSData *ref = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s.out%u", getenv("ANED_REFERENCE"), proc.args[j].symbol]];
                assert(ref.length >= proc.args[j].bytes);
                auto ptr = static_cast<const uint8_t *>(ref.bytes);
                auto &arg = proc.args[j];
                if (!arg.tensor_buffer && arg.tensor.rank >= 2 && getenv("ANED_PADDED")) {
                    size_t row = arg.tensor.shape[arg.tensor.rank - 1] * element_bytes(arg.tensor.data_type);
                    size_t pitch = (row + 63) & ~size_t(63);
                    assert(ref.length >= pitch * (arg.bytes / row));
                    auto &dense = expected.emplace_back(arg.bytes);
                    for (size_t y = 0; y < arg.bytes / row; ++y) memcpy(dense.data() + y * row, ptr + y * pitch, row);
                } else {
                    expected.emplace_back(ptr, ptr + arg.bytes);
                }
            }
            auto diff = compare(proc, expected, result);
            printf("apple cos=%.10f max=%.9g rel=%.9g ok=%d %s\n", diff.min_cos, diff.worst_max_abs,
                   diff.worst_rel_l2, diff.ok, diff.note.c_str());
            if (getenv("ANED_REQUIRE_MATCH")) assert(diff.ok);
        }
        if (round == 0 && getenv("ANED_STRESS")) {
            auto worker = [&] {
                @autoreleasepool {
                    for (int i = 0; i < 3; ++i) {
                        assert(load_or_compile_model(m, nil, true) == p);
                        assert(bnns_request(m, proc, index) == first);
                        graphs().reclaim(std::chrono::seconds(0));
                    }
                }
            };
            std::thread a(worker), b(worker);
            a.join();
            b.join();
            puts("concurrent BNNS load, evaluation and eviction passed");
        }
        [server unloadModel:m options:nil qos:0 withReply:nil];
        const char *error = nullptr;
        auto held = graphs().acquire(*p->bnns->source, error);
        assert(held && !graphs().reclaim(std::chrono::seconds(0)));
        const size_t bytes = held->value.size;
        held.reset();
        clear_memory();
        assert(graphs().reclaim(std::chrono::seconds(0)) == bytes);
        printf("reclaimed=%zu\n", bytes);
    }
    puts("BNNS hot loads, pinned eviction, cold cid and byte comparison passed");
}

// "pbze": blocks of LZFSE.
static NSData *packed(NSData *plain, size_t block = 1u << 30) {
    void *dl = dlopen("/usr/lib/libcompression.dylib", RTLD_LAZY);
    auto encode = (size_t (*)(uint8_t *, size_t, const uint8_t *, size_t, void *, int))dlsym(dl, "compression_encode_buffer");
    assert(encode);
    NSMutableData *out = [NSMutableData dataWithBytes:"pbze" length:4];
    auto number = [&](uint64_t v) { v = CFSwapInt64HostToBig(v); [out appendBytes:&v length:8]; };
    number(block);
    for (size_t at = 0; at < plain.length; at += block) {
        const size_t size = std::min<size_t>(block, plain.length - at);
        const auto *src = (const uint8_t *)plain.bytes + at;
        std::vector<uint8_t> buf(size + 4096);
        const size_t n = encode(buf.data(), buf.size(), src, size, nullptr, 0x801);
        assert(n);
        number(size);
        number(n);
        [out appendBytes:buf.data() length:n];
    }
    return out;
}

// x = relu(a), y = x + b. A segment that ends at x must not keep the shape of b in its configurations, and the file has
// either the trailing commas or the container that some system networks have. Espresso itself reads no commas in a container.
static TestModel *synthetic(NSString *dir, NSString *name, bool container, const char *pixels, NSDictionary *key) {
    NSMutableString *net = [NSMutableString stringWithFormat:
        @"{\"storage\":\"w.espresso.weights\",\"format_version\":200,\"analyses\":{},\"properties\":{},"
        "\"numerical_parameters\":{%s},\"configurations\":{", pixels];
    for (int w = 16; w <= 48; w += 16)
        [net appendFormat:@"\"w%d\":{\"input_shapes\":{\"a\":{\"n\":1,\"k\":2,\"h\":4,\"w\":%d},"
                           "\"b\":{\"n\":1,\"k\":2,\"h\":4,\"w\":%d}}},", w, w, w];
    [net appendString:@"},\"layers\":["
        "{\"type\":\"activation\",\"name\":\"x\",\"bottom\":\"a\",\"top\":\"x\",\"mode\":0,\"weights\":{}},"
        "{\"type\":\"elementwise\",\"name\":\"y\",\"bottom\":\"x,b\",\"top\":\"y\",\"operation\":0,"
        "\"alpha\":1,\"beta\":0,\"weights\":{},\"attributes\":{\"is_output\":1}},]}"];
    NSMutableDictionary *shapes = [NSMutableDictionary dictionary];
    for (NSString *blob in @[@"a", @"b", @"x", @"y"]) shapes[blob] = @{@"n":@1, @"k":@2, @"h":@4, @"w":@8, @"_rank":@4};
    if (container) {
        for (NSString *end in @[@"}", @"]"])
            [net replaceOccurrencesOfString:[@"," stringByAppendingString:end] withString:end options:0 range:NSMakeRange(0, net.length)];
    }
    NSData *data = [net dataUsingEncoding:NSUTF8StringEncoding];
    NSData *shape = [NSJSONSerialization dataWithJSONObject:@{@"layer_shapes":shapes} options:0 error:nil];
    const uint64_t none = 0;
    NSString *path = [dir stringByAppendingPathComponent:name];
    assert([container ? packed(data) : data writeToFile:[path stringByAppendingString:@".espresso.net"] atomically:YES]);
    assert([container ? packed(shape) : shape writeToFile:[path stringByAppendingString:@".espresso.shape"] atomically:YES]);
    assert([[NSData dataWithBytes:&none length:8] writeToFile:[dir stringByAppendingPathComponent:@"w.espresso.weights"] atomically:YES]);
    TestModel *m = model_for([path stringByAppendingString:@".espresso.net"].UTF8String);
    if (key) {
        NSData *json = [NSJSONSerialization dataWithJSONObject:key options:0 error:nil];
        m.key = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    }
    return m;
}

static void test_surfaces() {
    using S = x1e_ane::EspressoSurface;
    NSDictionary *image = @{@"use_direct_cvpixelbuffer":@1, @"scale":@2, @"bias_r":@10, @"bias_g":@20, @"bias_b":@30};
    NSDictionary *net = @{@"transform_params":@{@"image":image, @"mask":@{@"use_direct_cvpixelbuffer":@1}},
        @"numerical_parameters":@{@"flow":@{@"interleave_factor":@2}, @"logits":@{@"qspec.compute_path":@2, @"qspec.is_signed":@1,
                                  @"qspec.ratio_to_float_model":@4}, @"out":@{@"supported_4cc_formats":@"32BGRA"}}};
    auto surface = [&](const char *name, size_t channels, size_t wanted, bool out) {
        return x1e_ane::espresso_surface(net, name, channels, wanted, out);
    };
    // The channel count of the key is the client's word: one that does not fit the network must not select a layout.
    assert(surface("image", 3, 1, false).plain() && surface("image", 2, 4, false).plain() && surface("image", 3, 3, false).plain());
    assert(surface("image", 3, 4, true).plain() && surface("other", 4, 4, false).plain() && surface("flow", 3, 0, false).plain());
    assert(surface("mask", 1, 1, false).scale == 1 / 255.f && surface("out", 4, 0, true).type == S::Unsigned);
    auto check = [](const S &s, size_t channels, std::vector<float> values, std::vector<uint8_t> bytes) {
        Blob b;
        b.w = 2, b.h = 1, b.c = channels, b.n = 1;
        std::vector<float> data(values.size());
        b.bound->data = data.data();
        std::vector<uint8_t> memory(s.rows(1, 1) * s.row(2));
        memcpy(memory.data(), bytes.data(), bytes.size());
        x1e_ane::copy_espresso_surface<false>(memory.data(), s.row(2), s, b);
        assert(data == values);
        if (s.type == S::Unsigned) return;
        std::vector<uint8_t> back(memory.size());
        x1e_ane::copy_espresso_surface<true>(back.data(), s.row(2), s, b);
        assert(back == memory);
    };
    check(surface("image", 3, 4, false), 3, {16, 24, 24, 32, 32, 40}, {1, 2, 3, 4, 5, 6, 7, 8}); // BGRA to scaled RGB
    check(surface("flow", 2, 0, false), 2, {1, 2, -1, -2}, {0, 0x3c, 0, 0xbc, 0, 0x40, 0, 0xc0});
    auto logits = surface("logits", 1, 0, true);
    check(logits, 1, {.25, -.5}, {1, 0xfe});
    Blob b;
    b.w = 2, b.h = b.c = b.n = 1;
    float wide[] = {1000, -1000};
    b.bound->data = wide;
    std::vector<uint8_t> bytes(64);
    x1e_ane::copy_espresso_surface<true>(bytes.data(), 64, logits, b);
    assert(bytes[0] == 0x7f && bytes[1] == 0x80);
}

static void test_synthetic(const char *root) {
    test_surfaces();
    setenv("ANED_KEYS", "1", 1);
    NSString *dir = @(root);
    NSDictionary *first = @{@"isegment":@0, @"inputs":@{@"a":@{}}, @"outputs":@{@"x":@{}}};
    NSDictionary *second = @{@"isegment":@1, @"inputs":@{@"x_ctx_tx_default__0":@{}, @"b":@{}}, @"outputs":@{@"y":@{}}};
    for (bool container : {false, true}) {
        NSString *name = container ? @"packed" : @"plain";
        regression(synthetic(dir, name, container, "", first));
        regression(synthetic(dir, name, container, "", second));
        regression(synthetic(dir, name, container, "", nil));
    }
    const char *pixels = "\"b\":{\"supported_4cc_formats\":\"420YpCbCr8BiPlanarVideoRange\"}";
    regression(synthetic(dir, @"pixels", false, pixels, first));
    regression(synthetic(dir, @"bgra", false, "\"b\":{\"supported_4cc_formats\":\"32BGRA\"}", second));
    for (NSDictionary *key in @[second, @{}]) {
        auto p = load_or_compile_model(synthetic(dir, @"pixels", false, pixels, key.count ? key : nil), nil, false);
        assert(!program_is_ready(p) && p->fail_reason == "Espresso network exchanges two-plane video");
    }
    NSData *plain = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"plain.espresso.net"]];
    NSData *blocks = packed(plain, 100);
    NSString *file = [dir stringByAppendingPathComponent:@"blocks"];
    for (size_t size : {size_t(blocks.length), size_t(blocks.length - 1), size_t(30)}) {
        assert([[blocks subdataWithRange:NSMakeRange(0, size)] writeToFile:file atomically:YES]);
        NSData *back = x1e_ane::decode_espresso_file_data(file);
        assert(size == blocks.length ? [back isEqual:plain] : !back);
    }
    puts("synthetic segments, containers and pixel buffers passed");
}

// Run the system's own Espresso client against the service in this process, and the same network on the Neural Engine of
// this Mac as the reference. The client decides which procedure, surfaces and sizes a request carries.
static bool to_service = false;
static int requests = 0;

template <class F>
static void replace_client(const char *name, F make) {
    Method m = class_getInstanceMethod(objc_getClass("_ANEClient"), sel_registerName(name));
    assert(m);
    method_setImplementation(m, imp_implementationWithBlock(make(method_getImplementation(m), sel_registerName(name))));
}

static bool send_request(id model, id request) {
    auto list = [&](const char *name) { return ((NSArray *(*)(id, SEL))objc_msgSend)(request, sel_registerName(name)); };
    auto number = [](id o, const char *name) { return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(name)); };
    X1ECdspAneReq req{};
    req.structInSz = 3152;
    req.structOutCap = 64;
    req.scalarInCnt = 1;
    req.scalarIn[0] = 1;
    const uint64_t handle = ((uint64_t (*)(id, SEL))objc_msgSend)(model, sel_registerName("programHandle"));
    const uint32_t index = [number(request, "procedureIndex") unsignedIntValue];
    NSArray *arrays[] = {list("inputArray"), list("outputArray")}, *slots[] = {list("inputIndexArray"), list("outputIndexArray")};
    const uint32_t ni = [arrays[0] count], no = [arrays[1] count];
    memcpy(req.structIn, &handle, 8);
    memcpy(req.structIn + 0x01c, &index, 4);
    memcpy(req.structIn + 0x020, &ni, 4);
    memcpy(req.structIn + 0x81c, &no, 4);
    for (uint32_t i = 0; i < ni + no; ++i) {
        const bool out = i >= ni;
        id object = arrays[out][out ? i - ni : i];
        const uint32_t slot = [slots[out][out ? i - ni : i] unsignedIntValue];
        const auto surface = ((IOSurfaceRef (*)(id, SEL))objc_msgSend)(object, sel_registerName("ioSurface"));
        const uint32_t sid = IOSurfaceGetID(surface);
        if (getenv("ANED_TRACE")) printf("proc=%u %s slot=%u %zux%zu row=%zu size=%zu\n", index, out ? "out" : "in", slot,
            IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetBytesPerRow(surface), IOSurfaceGetAllocSize(surface));
        memcpy(req.structIn + 0x024 + 4 * i, &sid, 4);
        memcpy(req.structIn + 0x420 + 4 * i, &slot, 4);
    }
    X1ECdspAneResp resp{};
    handle_ane_send_request(req, resp);
    uint64_t cb[8];
    memcpy(cb, resp.structOut, sizeof cb);
    ++requests;
    const bool ok = !resp.kr && !cb[4];
    void (^done)(BOOL, NSError *) = ((id (*)(id, SEL))objc_msgSend)(request, sel_registerName("completionHandler"));
    if (done) done(ok, nil);
    return ok;
}

static void route_client() {
    using Load = BOOL (*)(id, SEL, id, id, unsigned, NSError **);
    using Map = BOOL (*)(id, SEL, id, id, BOOL, NSError **);
    using Unmap = void (*)(id, SEL, id, id);
    using Eval = BOOL (*)(id, SEL, id, id, id, unsigned, NSError **);
    replace_client("compileModel:options:qos:error:", [](IMP old, SEL sel) {
        return ^BOOL(id o, id model, id options, unsigned qos, NSError **error) {
            return to_service ? YES : ((Load)old)(o, sel, model, options, qos, error);
        };
    });
    replace_client("loadModel:options:qos:error:", [](IMP old, SEL sel) {
        return ^BOOL(id o, id model, id options, unsigned qos, NSError **error) {
            if (!to_service) return ((Load)old)(o, sel, model, options, qos, error);
            __block BOOL loaded = NO;
            [[X1EAneDaemonServer new] compileModel:model sandboxExtension:nil options:nil qos:0
                withReply:^(BOOL ok, NSDictionary *, NSString *cid, NSError *e) {
                    loaded = ok;
                    if (ok) ((void (*)(id, SEL, id))objc_msgSend)(model, sel_registerName("setCacheURLIdentifier:"), cid);
                    else if (error) *error = e;
                }];
            if (loaded) [[X1EAneDaemonServer new] loadModel:model sandboxExtension:nil options:nil qos:0
                withReply:^(BOOL ok, NSDictionary *attrs, uint64_t handle, uint64_t buffers, int8_t depth, uint32_t ni, uint32_t no,
                            NSString *, NSError *e) {
                    loaded = ok;
                    if (!ok && error) *error = e;
                    if (ok) ((void (*)(id, SEL, id, uint64_t, uint64_t, uint64_t, int8_t, uint32_t, uint32_t))objc_msgSend)(model,
                        sel_registerName("updateModelAttributes:state:programHandle:intermediateBufferHandle:queueDepth:numInputs:numOutputs:"),
                        attrs, 3, handle, buffers, depth, ni, no);
                }];
            return loaded;
        };
    });
    replace_client("unloadModel:options:qos:error:", [](IMP old, SEL sel) {
        return ^BOOL(id o, id model, id options, unsigned qos, NSError **error) {
            if (!to_service) return ((Load)old)(o, sel, model, options, qos, error);
            [[X1EAneDaemonServer new] unloadModel:model options:nil qos:0 withReply:nil];
            return YES;
        };
    });
    replace_client("mapIOSurfacesWithModel:request:cacheInference:error:", [](IMP old, SEL sel) {
        return ^BOOL(id o, id model, id request, BOOL cache, NSError **error) {
            return to_service ? YES : ((Map)old)(o, sel, model, request, cache, error);
        };
    });
    replace_client("unmapIOSurfacesWithModel:request:", [](IMP old, SEL sel) {
        return ^void(id o, id model, id request) { if (!to_service) ((Unmap)old)(o, sel, model, request); };
    });
    replace_client("evaluateWithModel:options:request:qos:error:", [](IMP old, SEL sel) {
        return ^BOOL(id o, id model, id options, id request, unsigned qos, NSError **error) {
            return to_service ? send_request(model, request) : ((Eval)old)(o, sel, model, options, request, qos, error);
        };
    });
}

static int run_client(const char *path, const char *configuration, std::vector<std::vector<float>> &results) {
    auto &api = x1e_ane::g_espresso_cpu_api();
    assert(api.load_symbols());
    // ANED_REFERENCE=cpu tells a difference between Apple's own engines from an error of the service.
    const bool cpu = !to_service && getenv("ANED_REFERENCE") && !strcmp(getenv("ANED_REFERENCE"), "cpu");
    void *context = api.create_context(cpu ? 0 : 10007, -1), *plan = context ? api.create_plan(context, 0) : nullptr;
    x1e_ane::EspressoNetHandle net{};
    assert(plan);
    if (api.plan_add_network(plan, path, cpu ? 65568 : 65552, &net)) return -100;
    if (*configuration && api.select_configuration(net, configuration)) return -101;
    if (int rc = api.plan_build(plan)) return rc;
    std::vector<x1e_ane::EspressoBuffer> outputs;
    outputs.reserve(256); // Espresso keeps the addresses
    auto each = [](const x1e_ane::EspressoBuffer &b, auto &&visit) {
        size_t n = 0;
        for (size_t batch = 0; batch < std::max<size_t>(1, b.batch_number); ++batch)
            for (size_t c = 0; c < std::max<size_t>(1, b.channels); ++c)
                for (size_t y = 0; y < std::max<size_t>(1, b.height); ++y)
                    for (size_t x = 0; x < std::max<size_t>(1, b.width); ++x)
                        visit(static_cast<float *>(b.data)[batch * b.stride_batch_number + c * b.stride_channels +
                                                          y * b.stride_height + x * (b.stride_width ?: 1)], n++);
    };
    for (int i = 0; const char *name = api.get_input_blob_name(net, i); ++i) {
        x1e_ane::EspressoBuffer b{};
        if (!x1e_ane::EspressoCpuPlan::bind_blob(api, net, name, false, b)) return -102;
        // Images are bytes; everything else is close to one.
        const auto layout = x1e_ane::espresso_surface(x1e_ane::read_espresso_json(@(path)), name, b.channels, b.channels, false);
        const float scale = layout.type == x1e_ane::EspressoSurface::Half ? 1 / 256.f : 1;
        if (getenv("ANED_TRACE")) printf("%s type=%d channels=%zu/%zu interleave=%zu scale=%g bias=%g swap=%d\n", name, layout.type,
            b.channels, layout.channels, layout.interleave, layout.scale, layout.bias[0], layout.swap);
        each(b, [scale](float &v, size_t k) { v = float((37 * k + 19) % 251) * scale; });
    }
    for (int i = 0; const char *name = api.get_output_blob_name(net, i); ++i) {
        if (!x1e_ane::EspressoCpuPlan::bind_blob(api, net, name, true, outputs.emplace_back())) return -103;
    }
    const int rc = api.plan_execute_sync(plan);
    for (auto &b : outputs) {
        auto &r = results.emplace_back();
        each(b, [&](float &v, size_t) { r.push_back(v); });
    }
    return rc;
}

static void test_client(const char *path, const char *configuration) {
    assert(dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW));
    route_client();
    std::vector<std::vector<float>> reference, ours;
    const int expected = run_client(path, configuration, reference);
    to_service = true;
    const int rc = run_client(path, configuration, ours);
    double worst = 1;
    for (size_t j = 0; !rc && !expected && j < ours.size(); ++j) {
        double aa = 0, ab = 0, bb = 0, delta = 0;
        for (size_t i = 0; i < ours[j].size(); ++i) {
            const double a = ours[j][i], b = reference[j][i];
            delta = std::max(delta, std::abs(a - b));
            aa += a * a, ab += a * b, bb += b * b;
        }
        const double cos = aa && bb ? ab / sqrt(aa * bb) : double(aa == bb);
        if (delta <= 1e-3) continue; // below the steps of an output that is all but zero
        worst = std::isfinite(cos) ? std::min(worst, cos) : -1;
        if (cos >= 0.99) continue;
        printf("  output %zu n=%zu cos=%.6f norms=%.6g %.6g:", j, ours[j].size(), cos, sqrt(aa), sqrt(bb));
        for (size_t i = 0; i < ours[j].size() && i < 4; ++i) printf(" %.5g/%.5g", ours[j][i], reference[j][i]);
        puts("");
    }
    printf("CLIENT\t%s\t%s\tapple=%d\tours=%d\trequests=%d\tcos=%.6f\n", path, *configuration ? configuration : "-", expected, rc,
           requests, rc || expected ? NAN : worst);
    _exit(0);
}

int main(int argc, char **argv) {
    setbuf(stdout, nullptr);
    assert(argc > 1);
    @autoreleasepool {
        X1ECdspAneReq invalid{};
        invalid.structInSz = 3152;
        invalid.structOutCap = 64;
        const uint64_t handle = 0x58314500eeee0001ULL;
        memcpy(invalid.structIn, &handle, 8);
        check_callbacks(invalid, false);
        if (getenv("ANED_BNNS")) {
            test_bnns_layouts();
            test_bnns(argv[1]);
        } else if (getenv("ANED_CLIENT")) {
            test_client(argv[1], argc > 2 ? argv[2] : "");
        } else if (getenv("ANED_SYNTHETIC")) {
            test_synthetic(argv[1]);
        } else if (getenv("ANED_KEYS")) {
            for (int i = 1; i < argc; ++i) @autoreleasepool {
                NSDictionary *capture = [NSDictionary dictionaryWithContentsOfFile:@(argv[i])];
                assert([capture[@"path"] length] && [capture[@"key"] length]);
                TestModel *m = model_for([capture[@"path"] UTF8String]);
                m.key = capture[@"key"];
                regression(m);
            }
        } else if (getenv("ANED_STRESS")) {
            test_legacy(argv[1]);
            test_mil();
            stress(argv[1]);
        } else if (getenv("ANED_MEMORY")) {
            memory_test(argc - 1, argv + 1);
        } else if (getenv("ANED_SEGMENT")) {
            test_segment(argv[1]);
        } else {
            for (int i = 1; i < argc; ++i) @autoreleasepool {
                regression(model_for(argv[i]));
            }
        }
    }
    return 0;
}
