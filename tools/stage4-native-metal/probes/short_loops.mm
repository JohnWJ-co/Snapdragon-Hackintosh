// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc short_loops.mm -framework Foundation -framework Metal -o short_loops
//
// Loops with two iterations over a local array. LLVM turns some of them into a loop that is left when a boolean changes
// after the first iteration. Every kernel is compiled a second time for the CPU and the results are compared; the last
// two run a number of times that depends on the input. The bodies are large enough for LLVM to leave the loops alone.
// Prints the GPU time of each kernel: on Adreno the first three should take about the same time.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cstdio>
#include <vector>
typedef unsigned int uint;
#define thread

#define KERNELS(...) __VA_ARGS__ static const char *const kSource = #__VA_ARGS__;
KERNELS(
    static void fill(thread uint *v, uint x) { for (uint k = 0; k < 16; k++) v[k] = x * (k * 7u + 3u) + (x >> k); }
    static uint fold(thread uint *v) { uint r = 0; for (uint k = 0; k < 16; k++) r = r * 31u + v[k]; return r; }
    static void part(thread uint *v, uint x, uint lap) {
        for (uint k = 0; k < 8; k++) v[lap * 8u + k] = v[(lap * 8u + ((x >> k) & 7u)) & 15u] * 5u + (v[15u - lap * 8u - k] ^ x);
    }
    static void advance(thread uint *v, uint x, uint lap) {
        part(v, x, lap); part(v, x * 3u, lap); part(v, x * 5u, lap); part(v, x * 7u, lap);
        part(v, x * 9u, lap); part(v, x * 11u, lap); part(v, x * 13u, lap); part(v, x * 15u, lap);
    }
    static uint two_laps(uint x) {
        uint v[16]; fill(v, x); uint lap = 0; bool first = true;
        while (true) { advance(v, x, lap); lap++; if (!first) break; first = false; }
        return fold(v);
    }
    static uint two_laps_negated(uint x) {
        uint v[16]; fill(v, x); uint lap = 0; bool done = false;
        while (true) { advance(v, x, lap); lap++; if (done) break; done = true; }
        return fold(v);
    }
    static uint counted(uint x) {
        uint v[16]; fill(v, x);
        for (uint lap = 0; lap < 2; lap++) advance(v, x, lap);
        return fold(v);
    }
    static uint value_used_inside(uint x) {
        uint v[16]; fill(v, x); uint lap = 0; uint r = 1; bool first = true;
        while (true) { advance(v, x, lap); r = first ? r + v[x & 15u] : r * v[lap]; lap++; if (!first) break; first = false; }
        return fold(v) ^ r;
    }
    static uint second_exit(uint x) {
        uint v[16]; fill(v, x); uint lap = 0; bool first = true;
        while (true) { advance(v, x, lap); lap++; if ((v[x & 7u] & 3u) == 1u) break; v[lap] += 9u; if (!first) break; first = false; }
        return fold(v) + lap;
    }
    static uint nested(uint x) {
        uint v[16]; fill(v, x); uint a = 0; bool outer = true;
        while (true) {
            bool inner = true; uint b = 0;
            while (true) { advance(v, x + a, b); b++; if (!inner) break; inner = false; }
            v[a] ^= b; a++; if (!outer) break; outer = false;
        }
        return fold(v);
    }
    static uint depends_on_input(uint x) {
        uint v[16]; fill(v, x); uint lap = 0; bool first = true;
        while (true) { advance(v, x, lap & 1u); lap++; if (!first && lap > (x & 5u)) break; first = false; }
        return fold(v) + lap;
    }
    static uint cleared_later(uint x) {
        uint v[16]; fill(v, x); uint lap = 0; bool more = true;
        while (true) { advance(v, x, lap & 1u); lap++; if (!more) break; more = (x >> lap) & 1u; }
        return fold(v) + lap;
    }
)

#define LIST(X) X(two_laps) X(two_laps_negated) X(counted) X(value_used_inside) X(second_exit) X(nested) X(depends_on_input) X(cleared_later)

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSMutableString *source = [NSMutableString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n%s\n", kSource];
#define ENTRY(f) [source appendString:@"kernel void k_" #f "(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = " #f "(i * 2654435761u); }\n"];
        LIST(ENTRY)
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { printf("%s\n", error.localizedDescription.UTF8String); return 2; }
        const uint n = 1u << 20;
        id<MTLBuffer> out = [device newBufferWithLength:n * 4u options:MTLResourceStorageModeShared];
        int wrongKernels = 0;
        struct Entry { const char *name; uint (*reference)(uint); };
#define ROW(f) {#f, f},
        const Entry entries[] = {LIST(ROW)};
        printf("%s\n", device.name.UTF8String);
        for (const Entry &e : entries) {
            id<MTLComputePipelineState> pso =
                [device newComputePipelineStateWithFunction:[library newFunctionWithName:[@"k_" stringByAppendingString:@(e.name)]] error:&error];
            if (!pso) { printf("%-20s no pipeline: %s\n", e.name, error.localizedDescription.UTF8String); wrongKernels++; continue; }
            double best = 1e9;
            for (int run = 0; run < 5; run++) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:out offset:0 atIndex:0];
                [enc dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                best = std::min(best, (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
            }
            uint wrong = 0;
            const uint *o = (const uint *)out.contents;
            for (uint i = 0; i < n; i++) wrong += o[i] != e.reference(i * 2654435761u);
            printf("%-20s %7.2f ms  %u of %u wrong\n", e.name, best, wrong, n);
            wrongKernels += wrong != 0;
        }
        printf("%d kernels wrong\n", wrongKernels);
        return wrongKernels != 0;
    }
}
