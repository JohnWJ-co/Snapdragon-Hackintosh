// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc math_intrinsics.mm -framework Foundation -framework Metal -o math_intrinsics
// ./math_intrinsics
//
// Arithmetic that the compiler of the shaders has to build from other instructions, checked against the processor. Every
// function is a pipeline of its own, so one that does not compile is reported and the others still run.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <vector>

static constexpr size_t kCount = 4096;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int bad;

// Runs `body` over kCount items of `type` in a, b, c, with the result in r.
static id<MTLBuffer> run(const char *name, NSString *type, NSString *body, NSArray<id<MTLBuffer>> *in, size_t bytes) {
    NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\ntypedef %@ T;\n"
        "kernel void k(device const T *pa [[buffer(0)]], device const T *pb [[buffer(1)]], device const T *pc [[buffer(2)]],\n"
        "              device T *pr [[buffer(3)]], uint i [[thread_position_in_grid]]) {\n"
        "    T a = pa[i], b = pb[i], c = pc[i], r; %@; pr[i] = r; }\n", type, body];
    NSError *error = nil;
    id<MTLLibrary> library = [dev newLibraryWithSource:source options:nil error:&error];
    id<MTLFunction> function = [library newFunctionWithName:@"k"];
    id<MTLComputePipelineState> state = function ? [dev newComputePipelineStateWithFunction:function error:&error] : nil;
    if (!state) {
        printf("FAIL %-22s %s\n", name, error.localizedDescription.UTF8String);
        ++bad;
        return nil;
    }
    id<MTLBuffer> out = [dev newBufferWithLength:kCount * bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    for (NSUInteger i = 0; i < 3; ++i) [encoder setBuffer:in[i] offset:0 atIndex:i];
    [encoder setBuffer:out offset:0 atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    return commands.error ? nil : out;
}

template <class T> static NSArray<id<MTLBuffer>> *inputs(const std::function<T(int, size_t)> &value) {
    NSMutableArray *list = [NSMutableArray array];
    for (int k = 0; k < 3; ++k) {
        id<MTLBuffer> buffer = [dev newBufferWithLength:kCount * sizeof(T) options:MTLResourceStorageModeShared];
        for (size_t i = 0; i < kCount; ++i) static_cast<T *>(buffer.contents)[i] = value(k, i);
        [list addObject:buffer];
    }
    return list;
}

template <class T> static void integers(const char *name, NSString *type, NSString *body, const std::function<__int128(__int128, __int128, __int128)> &expected) {
    std::mt19937_64 rng(7);
    using L = std::numeric_limits<T>;
    const T edges[] = {0, 1, 2, T(-1), T(-2), L::min(), L::max(), T(L::max() - 1), T(L::min() + 1)};
    auto *in = inputs<T>([&](int, size_t i) { return i % 3 ? T(rng() >> (rng() % (8 * sizeof(T)))) : edges[rng() % 9]; });
    id<MTLBuffer> out = run(name, type, body, in, sizeof(T));
    if (!out) return;
    int wrong = 0;
    for (size_t i = 0; i < kCount; ++i) {
        T v[3];
        for (int k = 0; k < 3; ++k) v[k] = static_cast<const T *>(in[k].contents)[i];
        wrong += static_cast<const T *>(out.contents)[i] != T(expected(v[0], v[1], v[2]));
    }
    printf("%s %-22s wrong=%d\n", wrong ? "FAIL" : "ok  ", name, wrong);
    bad += wrong != 0;
}

template <class T> static void reals(const char *name, NSString *type, NSString *body, double low, double high, double limit,
                                     const std::function<double(double)> &expected) {
    std::mt19937 rng(11);
    auto *in = inputs<T>([&](int, size_t i) { return T(i < 2 ? (i ? high : low) : low + (high - low) * (rng() / 4294967296.0) * (i % 4 ? 1 : 0.01)); });
    id<MTLBuffer> out = run(name, type, body, in, sizeof(T));
    if (!out) return;
    double worst = 0, at = 0;
    for (size_t i = 0; i < kCount; ++i) {
        const double x = static_cast<const T *>(in[0].contents)[i], y = static_cast<const T *>(out.contents)[i], want = expected(x);
        const double error = std::fabs(y - want) / std::max(1.0, std::fabs(want));
        if (!(error <= worst)) worst = error, at = x;
    }
    printf("%s %-22s error=%.2g at %g\n", worst <= limit ? "ok  " : "FAIL", name, worst, at);
    bad += !(worst <= limit);
}

template <class T> static void family(NSString *type) {
    using W = __int128;
    const W lo = std::numeric_limits<T>::min(), hi = std::numeric_limits<T>::max();
    const char *t = type.UTF8String;
    auto label = [&](const char *op) { static char text[64]; snprintf(text, sizeof(text), "%s %s", op, t); return text; };
    integers<T>(label("addsat"), type, @"r = addsat(a, b)", [=](W a, W b, W) { return std::clamp(a + b, lo, hi); });
    integers<T>(label("subsat"), type, @"r = subsat(a, b)", [=](W a, W b, W) { return std::clamp(a - b, lo, hi); });
    integers<T>(label("hadd"), type, @"r = hadd(a, b)", [](W a, W b, W) { return (a + b) >> 1; });
    integers<T>(label("rhadd"), type, @"r = rhadd(a, b)", [](W a, W b, W) { return (a + b + 1) >> 1; });
    integers<T>(label("mulhi"), type, @"r = mulhi(a, b)", [](W a, W b, W) { return (a * b) >> (8 * sizeof(T)); });
    integers<T>(label("max3"), type, @"r = max3(a, b, c)", [](W a, W b, W c) { return std::max(std::max(a, b), c); });
    integers<T>(label("min3"), type, @"r = min3(a, b, c)", [](W a, W b, W c) { return std::min(std::min(a, b), c); });
    integers<T>(label("median3"), type, @"r = median3(a, b, c)", [](W a, W b, W c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); });
}

int main() {
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        printf("%s\n", dev.name.UTF8String);
        family<int>(@"int"); family<uint32_t>(@"uint"); family<short>(@"short"); family<uint16_t>(@"ushort");
        // The optimizer of Metal turns these into llvm.usub.sat.
        integers<uint32_t>("a > b ? a - b : 0", @"uint", @"r = a > b ? a - b : 0", [](__int128 a, __int128 b, __int128) { return a > b ? a - b : 0; });
        integers<uint16_t>("max(a, b) - b", @"ushort", @"r = max(a, b) - b", [](__int128 a, __int128 b, __int128) { return std::max(a, b) - b; });
        integers<uint64_t>("a > b ? a - b : 0 (64)", @"ulong", @"r = a > b ? a - b : 0", [](__int128 a, __int128 b, __int128) { return a > b ? a - b : 0; });
        for (int half = 0; half < 2; ++half) {
            auto test = [&](const char *name, NSString *body, double low, double high, double limit, const std::function<double(double)> &f) {
                char label[64];
                snprintf(label, sizeof(label), "%s%s", name, half ? " half" : "");
                if (half) reals<__fp16>(label, @"half", body, low, high, 1.5e-3, f);
                else reals<float>(label, @"float", body, low, high, limit, f);
            };
            test("sincos, sine", @"T k; r = sincos(a, k)", -8, 8, 1e-5, [](double x) { return sin(x); });
            test("sincos, cosine", @"sincos(a, r)", -8, 8, 1e-5, [](double x) { return cos(x); });
            test("sinpi", @"r = sinpi(a)", -20, 20, 1e-5, [](double x) { return sin(M_PI * x); });
            test("cospi", @"r = cospi(a)", -20, 20, 1e-5, [](double x) { return cos(M_PI * x); });
            test("tanpi", @"r = tanpi(a)", -0.24, 0.24, 1e-5, [](double x) { return tan(M_PI * x); });
            test("asinh", @"r = precise::asinh(a)", -50, 50, 1e-5, [](double x) { return asinh(x); });
            test("acosh", @"r = acosh(a)", 1, 50, 1e-5, [](double x) { return acosh(x); });
            test("atanh", @"r = atanh(a)", -0.95, 0.95, 1e-5, [](double x) { return atanh(x); });
        }
        reals<float>("asinh, large", @"float", @"r = precise::asinh(a)", 1, 1e30, 1e-5, [](double x) { return asinh(x); });
        reals<float>("asinh, tiny", @"float", @"r = precise::asinh(a * 1e-4f) * 1e4f", -1, 1, 1e-6, [](double x) { return asinh(x * double(1e-4f)) * double(1e4f); });
    }
    printf(bad ? "%d failed\n" : "all passed\n", bad);
    return bad != 0;
}
