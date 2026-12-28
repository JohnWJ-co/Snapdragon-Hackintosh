/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* espresso-layers <net> [min rel_l2] [scale]: runs a network on the NPU and on Apple's processor engine with every
 * intermediate blob declared as an output, and prints where the two part. Layers that fusion removes are kept here.
 * "own" is the error a layer adds when its inputs are taken from the processor (single-layer networks). */
#include <chrono>
#include <string>
#include <unordered_map>
#include <vector>
#import <Foundation/Foundation.h>
#include "../ane_bridge/X1EAneCore.hpp"
#include "../ane_bridge/X1EAneEspressoCpu.hpp"
#include "../ane_bridge/X1EAneEspressoCompiler.hpp"
using namespace x1e_ane;
using Clock = std::chrono::steady_clock;
static double ms(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }
static IOSurfaceRef surface(uint32_t w, uint32_t rows) {
    const size_t row = (w * 2u + 63u) & ~63u;
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{(id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(rows), (id)kIOSurfaceBytesPerElement : @2,
        (id)kIOSurfaceBytesPerRow : @(row), (id)kIOSurfaceAllocSize : @((row * rows + 4095u) & ~4095u), (id)kIOSurfacePixelFormat : @(0x4C303068)});
}
static const char *op_names[] = {"?", "GEMM", "GEMM_W8", "CONV", "DWCONV3", "BINARY", "ACT", "NORM", "SOFTMAX", "POOL", "RESIZE", "CONCAT", "COPY", "TRANSPOSE",
                                 "MATMUL", "SLICE", "TILE", "REDUCE", "GATHER", "SELECT", "PAD", "BGRA"};
static bool prof(uint32_t cmd, std::vector<uint32_t> *out) {
    auto &st = g_state();
    x1e_npu_buf_t b = {};
    if (out && st.rpc.alloc(st.sess, 8192u, 0u, &b) != 0) return false;
    x1e_npu_arg_t a[2] = {{&cmd, 4u, 0u, 0u}, {nullptr, 8192u, b.buf_id, 0u}};
    const int rc = st.rpc.invoke(st.sess, st.skel_mod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_PROF_CTRL, 1u, out ? 1u : 0u), a, 5000u);
    if (out) { auto *w = static_cast<uint32_t *>(b.cpu_ptr); if (rc == 0) out->assign(w, w + 2048); st.rpc.free_buf(st.sess, &b); }
    return rc == 0;
}
static void print_profile(const CompiledModelPlan &plan) {
    std::vector<uint32_t> t;
    if (!prof(2u, &t) || t.size() < 2u || plan.procs.empty()) { printf("no profile\n"); return; }
    auto &bytes = plan.procs[0].exec_plan;
    x1e_npu_graph_hdr_t h; memcpy(&h, bytes.data(), sizeof h);
    auto *ops = reinterpret_cast<const x1e_npu_graph_op_t *>(bytes.data() + sizeof h + h.n_tensors * sizeof(x1e_npu_graph_tensor_t));
    struct One { uint32_t us, i; }; std::vector<One> all; double sum[32] = {}; uint32_t count[32] = {};
    for (uint32_t i = 0; i < h.n_ops && i < t[0]; ++i) { all.push_back({t[2 + i], i}); sum[ops[i].opcode & 31u] += t[2 + i]; ++count[ops[i].opcode & 31u]; }
    std::sort(all.begin(), all.end(), [](One a, One b) { return a.us > b.us; });
    printf("DSP %.2f ms in %u operations (%u in plan):", t[1] / 1000.0, t[0], h.n_ops);
    for (int k = 0; k < 22; ++k) if (sum[k] >= 100.0) printf(" %s*%u=%.2f", op_names[k], count[k], sum[k] / 1000.0);
    printf("\n");
    for (size_t k = 0; k < all.size() && k < 8u; ++k) {
        auto &o = ops[all[k].i];
        printf("  op %-4u %-9s %8.2f ms  flags=%x act=%u p=", all[k].i, op_names[o.opcode % 22u], all[k].us / 1000.0, o.flags, o.act);
        for (int q = 0; q < 12; ++q) printf("%d,", int(o.p[q]));
        printf("\n");
    }
}
template <class F> static void each(EspressoCpuPlan::BlobSpec &b, F f) {
    auto &e = *b.bound; size_t i = 0;
    for (size_t n = 0; n < b.n; ++n) for (size_t k = 0; k < b.c; ++k) for (size_t h = 0; h < b.h; ++h) for (size_t w = 0; w < b.w; ++w)
        f(static_cast<float *>(e.data)[n * e.stride_batch_number + k * e.stride_channels + h * e.stride_height + w * (e.stride_width ?: 1)], i++);
}
int main(int argc, char **argv) { @autoreleasepool {
    if (argc < 2) return 2;
    const double shown = argc > 2 ? atof(argv[2]) : 0.005, scale = argc > 3 ? atof(argv[3]) : 1.0;
    NSString *net = resolve_espresso_net_path([NSURL fileURLWithPath:@(argv[1])]) ?: @(argv[1]);
    auto make = [&](const std::vector<std::string> &blobs) {
        auto p = std::make_shared<EspressoCpuPlan>();
        p->net_path = p->orig_net_path = net.UTF8String;
        if (!blobs.empty()) {
            EspressoCpuPlan probe; probe.net_path = p->net_path;
            if (!probe.rebuild("")) return std::shared_ptr<EspressoCpuPlan>();
            for (auto &b : probe.inputs) { EspressoCpuPlan::BlobSpec s; s.name = b.name; p->inputs.push_back(std::move(s)); }
            for (auto &b : blobs) { EspressoCpuPlan::BlobSpec s; s.name = b; p->outputs.push_back(std::move(s)); }
        }
        if (!p->rebuild("")) { printf("Espresso: %s\n", p->fail_reason.c_str()); return std::shared_ptr<EspressoCpuPlan>(); }
        p->input_surfaces.resize(p->inputs.size()); p->output_surfaces.resize(p->outputs.size());
        return p;
    };
    auto whole = make({});
    if (!whole) return 1;
    std::shared_ptr<CompiledModelPlan> plan; std::shared_ptr<EspressoDynamicPlan> dyn; std::string why;
    const bool all_ok = compile_espresso_npu_from_plan(whole, plan, dyn, why);
    if (!all_ok) { printf("compile: %s\n", why.c_str()); return 1; }
    NSDictionary *dict = read_espresso_json(net);
    std::unordered_map<std::string, std::string> kind;
    std::vector<std::string> tops;
    std::unordered_map<std::string, bool> kept;
    for (auto &L : dyn->layers) for (auto &t : L.tops) kept[t] = true;
    const bool every = getenv("LAYERS_ALL") != nullptr;
    for (NSDictionary *l in dict[@"layers"]) for (auto &t : esp_detail::split_comma_names(l[@"top"])) {
        std::string k = [l[@"type"] UTF8String];
        if ([k.c_str() ? @(k.c_str()) : @"" isEqual:@"elementwise"]) k += "=" + std::string([[l[@"operation"] description] UTF8String]);
        if (k == "activation") k += "=" + std::string([[l[@"mode"] description] UTF8String]);
        kind[t] = k;
        if (every || kept[t]) tops.push_back(t);
    }
    std::unordered_map<std::string, std::vector<uint16_t>> values;
    const bool own = getenv("LAYERS_OWN") != nullptr;
    auto run = [&](const std::vector<std::string> &blobs, bool print) {
        auto cpu = make(blobs);
        std::shared_ptr<CompiledModelPlan> npu; std::shared_ptr<EspressoDynamicPlan> d; std::string error;
        if (!cpu) return false;
        if (!compile_espresso_npu_from_plan(cpu, npu, d, error)) { printf("compile: %s\n", error.c_str()); return false; }
        auto &sp = *cpu->shape_cache.back();
        std::vector<IOSurfaceRef> in, out;
        for (auto &b : sp.inputs) {
            uint32_t seed = 7u;
            std::vector<uint16_t> half(b.elms());
            float smooth = 0.5f;
            each(b, [&](float &x, size_t i) {
                seed = seed * 1664525u + 1013904223u;
                smooth += ((seed >> 8) / 16777216.0f - 0.5f) * 0.25f;
                smooth = std::min(1.0f, std::max(0.0f, smooth));
                half[i] = f32_to_f16_bits(float(smooth * scale)); x = f16_bits_to_f32(half[i]);
            });
            IOSurfaceRef s = surface(uint32_t(b.w), uint32_t(b.elms() / b.w));
            iosurface_copy_from_f16(s, half.data(), uint32_t(half.size()));
            in.push_back(s);
            if (own) values[b.name] = std::move(half);
        }
        for (auto &b : sp.outputs) out.push_back(surface(uint32_t(b.w), uint32_t(b.elms() / b.w)));
        const char *msg = nullptr;
        bool ok = false; double npu_ms = 1e9, cpu_ms = 1e9;
        for (int k = 0; k < (blobs.empty() ? 4 : 1); ++k) {
            auto t = Clock::now();
            ok = exec_plan_on_surfaces(npu, npu->procs.empty() ? -1 : 0, in.data(), nullptr, in.size(), out.data(), nullptr, out.size(), nullptr, &msg);
            npu_ms = std::min(npu_ms, ms(t));
            t = Clock::now();
            g_espresso_cpu_api().plan_execute_sync(sp.plan);
            cpu_ms = std::min(cpu_ms, ms(t));
        }
        if (blobs.empty() && ok && prof(1u, nullptr)) {
            exec_plan_on_surfaces(npu, npu->procs.empty() ? -1 : 0, in.data(), nullptr, in.size(), out.data(), nullptr, out.size(), nullptr, &msg);
            print_profile(*npu); prof(0u, nullptr);
        }
        if (blobs.empty()) printf("network: %zu layers, NPU %.2f ms, processor %.2f ms%s%s\n", d->layers.size(), npu_ms, cpu_ms, ok ? "" : ", NPU failed: ", ok ? "" : msg ?: "?");
        for (size_t j = 0; ok && j < out.size(); ++j) {
            auto &b = sp.outputs[j];
            std::vector<uint16_t> half(b.elms());
            iosurface_copy_to_f16(out[j], half.data(), uint32_t(half.size()));
            double dot = 0, na = 0, nb = 0, err = 0, worst = 0, peak = 0;
            each(b, [&](float &x, size_t i) {
                const double a = f16_bits_to_f32(half[i]), c = x;
                dot += a * c; na += a * a; nb += c * c; err += (a - c) * (a - c);
                worst = std::max(worst, std::fabs(a - c)); peak = std::max(peak, std::fabs(c));
            });
            if (own) { auto &v = values[b.name]; v.resize(b.elms()); each(b, [&](float &x, size_t i) { v[i] = f32_to_f16_bits(x); }); }
            const double rel = nb > 0 ? std::sqrt(err / nb) : worst;
            if (print || blobs.empty() || !(rel < shown))
                printf("%-9s %-16s rel=%.5f cos=%.6f max=%.4g peak=%.4g %zux%zux%zux%zu %s\n", blobs.empty() ? "OUTPUT" : "", kind[b.name].c_str(), rel,
                       dot / std::sqrt(na * nb + 1e-30), worst, peak, b.n, b.c, b.h, b.w, b.name.c_str());
        }
        for (auto s : in) CFRelease(s);
        for (auto s : out) CFRelease(s);
        fflush(stdout);
        if (!ok && !blobs.empty()) printf("failed (%s): %s .. %s\n", msg ?: "?", blobs.front().c_str(), blobs.back().c_str());
        return ok;
    };
    run({}, true);
    const size_t step = getenv("LAYERS_STEP") ? size_t(atoi(getenv("LAYERS_STEP"))) : 48u;
    for (size_t i = 0; i < tops.size(); i += step) @autoreleasepool {
        run({tops.begin() + i, tops.begin() + std::min(tops.size(), i + step)}, shown == 0.0);
    }
    if (own) {
        NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"layers-%d", getpid()]];
        NSString *storage = dict[@"storage"] ?: @"model.espresso.weights", *base = net.stringByDeletingLastPathComponent;
        [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        [NSFileManager.defaultManager createSymbolicLinkAtPath:[dir stringByAppendingPathComponent:storage]
                                           withDestinationPath:[base stringByAppendingPathComponent:storage] error:nil];
        NSString *shape = [[net substringToIndex:net.length - 4] stringByAppendingString:@".shape"];
        NSString *one = [dir stringByAppendingPathComponent:@"model.espresso.net"];
        [NSFileManager.defaultManager createSymbolicLinkAtPath:[dir stringByAppendingPathComponent:@"model.espresso.shape"] withDestinationPath:shape error:nil];
        for (NSDictionary *l in dict[@"layers"]) @autoreleasepool {
            NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:dict]; d[@"layers"] = @[l]; [d removeObjectForKey:@"configurations"];
            auto tops1 = esp_detail::split_comma_names(l[@"top"]);
            if (tops1.empty() || !kept[tops1[0]] || [l[@"type"] isEqual:@"load_constant"]) continue;
            [[NSJSONSerialization dataWithJSONObject:d options:0 error:nil] writeToFile:one atomically:YES];
            auto cpu = std::make_shared<EspressoCpuPlan>(); cpu->net_path = cpu->orig_net_path = one.UTF8String;
            if (!cpu->rebuild("")) { printf("own %s: %s\n", tops1[0].c_str(), cpu->fail_reason.c_str()); continue; }
            cpu->input_surfaces.resize(cpu->inputs.size()); cpu->output_surfaces.resize(cpu->outputs.size());
            std::shared_ptr<CompiledModelPlan> npu; std::shared_ptr<EspressoDynamicPlan> dd; std::string error;
            if (!compile_espresso_npu_from_plan(cpu, npu, dd, error)) { printf("own %s: %s\n", tops1[0].c_str(), error.c_str()); continue; }
            auto &sp = *cpu->shape_cache.back();
            std::vector<IOSurfaceRef> in, out; bool have = true;
            for (auto &b : sp.inputs) {
                auto v = values.find(b.name);
                if (v == values.end() || v->second.size() != b.elms()) { have = false; break; }
                each(b, [&](float &x, size_t i) { x = f16_bits_to_f32(v->second[i]); });
                in.push_back(surface(uint32_t(b.w), uint32_t(b.elms() / b.w)));
                iosurface_copy_from_f16(in.back(), v->second.data(), uint32_t(b.elms()));
            }
            for (auto &b : sp.outputs) out.push_back(surface(uint32_t(b.w), uint32_t(b.elms() / b.w)));
            const char *msg = nullptr;
            if (!have) printf("own %s: no input value\n", tops1[0].c_str());
            else if (!exec_plan_on_surfaces(npu, npu->procs.empty() ? -1 : 0, in.data(), nullptr, in.size(), out.data(), nullptr, out.size(), nullptr, &msg))
                printf("own %s: failed: %s\n", tops1[0].c_str(), msg ?: "?");
            else {
                g_espresso_cpu_api().plan_execute_sync(sp.plan);
                for (size_t j = 0; j < out.size(); ++j) {
                    auto &b = sp.outputs[j]; std::vector<uint16_t> half(b.elms());
                    iosurface_copy_to_f16(out[j], half.data(), uint32_t(half.size()));
                    double nb = 0, err = 0, ideal = 0, worst = 0, peak = 0;
                    each(b, [&](float &x, size_t i) {
                        const double a = f16_bits_to_f32(half[i]), c = x, r = f16_bits_to_f32(f32_to_f16_bits(x));
                        nb += c * c; err += (a - c) * (a - c); ideal += (r - c) * (r - c);
                        worst = std::max(worst, std::fabs(a - c)); peak = std::max(peak, std::fabs(c));
                    });
                    const double rel = nb > 0 ? std::sqrt(err / nb) : worst;
                    if (shown == 0.0 || !(rel < shown))
                        printf("own       %-16s rel=%.6f ideal=%.6f max=%.4g peak=%.4g %zux%zux%zux%zu %s\n", kind[b.name].c_str(), rel, nb > 0 ? std::sqrt(ideal / nb) : 0.0,
                               worst, peak, b.n, b.c, b.h, b.w, b.name.c_str());
                }
            }
            for (auto s : in) CFRelease(s);
            for (auto s : out) CFRelease(s);
            fflush(stdout);
        }
        for (NSString *f in @[storage, @"model.espresso.shape", @"model.espresso.net"]) unlink([dir stringByAppendingPathComponent:f].UTF8String);
        rmdir(dir.UTF8String);
    }
    fflush(stdout); _exit(0);
} }
