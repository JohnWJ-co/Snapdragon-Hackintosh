// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc mps_reduce.mm -framework Foundation -framework Metal \
//     -framework MetalPerformanceShaders -o mps_reduce
// ./mps_reduce
//
// Reductions of Metal Performance Shaders over random images, checked against the processor. Their kernels add up in steps
// of the SIMD group and know widths up to 32: with a wider group they leave values out without an error.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <random>
#include <vector>

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int bad;

struct Shape { NSUInteger w, h, c; };
using Tensor = std::vector<float>; // channel, then row, then column

static MPSImage *image(Shape s, const Tensor *data) {
    MPSImageDescriptor *d = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat32
                                                                          width:s.w height:s.h featureChannels:s.c];
    d.storageMode = MTLStorageModeShared;
    MPSImage *i = [[MPSImage alloc] initWithDevice:dev imageDescriptor:d];
    if (data) [i writeBytes:data->data() dataLayout:MPSDataLayoutFeatureChannelsxHeightxWidth imageIndex:0];
    return i;
}

static void check(const char *name, Shape s, const Tensor &got, const Tensor &want) {
    double worst = 0;
    for (size_t i = 0; i < want.size(); ++i) {
        const double e = std::fabs(got[i] - want[i]) / std::max(1.0, std::fabs(double(want[i])));
        if (!(e <= worst)) worst = e;
    }
    const bool ok = worst < 2e-4;
    printf("%s %-18s %4lux%lux%-3lu error=%.2g\n", ok ? "ok  " : "FAIL", name, s.w, s.h, s.c, worst);
    bad += !ok;
}

static bool run(const std::function<void(id<MTLCommandBuffer>)> &encode) {
    id<MTLCommandBuffer> b = [queue commandBuffer];
    encode(b);
    [b commit];
    [b waitUntilCompleted];
    return !b.error;
}

int main() {
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        printf("%s\n", dev.name.UTF8String);
        std::mt19937 rng(3);
        for (Shape s : {Shape{7, 5, 4}, Shape{20, 3, 8}, Shape{33, 9, 40}, Shape{64, 64, 4}, Shape{100, 17, 160}, Shape{257, 130, 12}}) {
            Tensor x(s.w * s.h * s.c);
            for (float &v : x) v = rng() / 4294967296.f;
            MPSImage *in = image(s, &x);
            struct Kind { const char *name; Class type; int axis, op; };
            const Kind kinds[] = {
                {"row sum", MPSNNReduceRowSum.class, 0, 0},         {"row mean", MPSNNReduceRowMean.class, 0, 1},
                {"row min", MPSNNReduceRowMin.class, 0, 2},         {"row max", MPSNNReduceRowMax.class, 0, 3},
                {"column sum", MPSNNReduceColumnSum.class, 1, 0},   {"column mean", MPSNNReduceColumnMean.class, 1, 1},
                {"column min", MPSNNReduceColumnMin.class, 1, 2},   {"column max", MPSNNReduceColumnMax.class, 1, 3},
                {"channel sum", MPSNNReduceFeatureChannelsSum.class, 2, 0},
                {"channel mean", MPSNNReduceFeatureChannelsMean.class, 2, 1},
                {"channel min", MPSNNReduceFeatureChannelsMin.class, 2, 2},
                {"channel max", MPSNNReduceFeatureChannelsMax.class, 2, 3},
            };
            for (const Kind &k : kinds) {
                Shape o = s;
                (k.axis == 0 ? o.w : k.axis == 1 ? o.h : o.c) = 1;
                const NSUInteger n = k.axis == 0 ? s.w : k.axis == 1 ? s.h : s.c;
                Tensor want(o.w * o.h * o.c), got(want.size());
                for (NSUInteger c = 0; c < o.c; ++c) for (NSUInteger y = 0; y < o.h; ++y) for (NSUInteger q = 0; q < o.w; ++q) {
                    double r = k.op == 2 ? INFINITY : k.op == 3 ? -INFINITY : 0;
                    for (NSUInteger i = 0; i < n; ++i) {
                        const double v = x[((k.axis == 2 ? i : c) * s.h + (k.axis == 1 ? i : y)) * s.w + (k.axis == 0 ? i : q)];
                        r = k.op == 2 ? std::min(r, v) : k.op == 3 ? std::max(r, v) : r + v;
                    }
                    want[(c * o.h + y) * o.w + q] = float(k.op == 1 ? r / n : r);
                }
                MPSImage *out = image(o, nullptr);
                MPSNNReduceUnary *kernel = [[k.type alloc] initWithDevice:dev];
                if (!run([&](id<MTLCommandBuffer> b) { [kernel encodeToCommandBuffer:b sourceImage:in destinationImage:out]; }))
                    printf("command buffer failed\n");
                [out readBytes:got.data() dataLayout:MPSDataLayoutFeatureChannelsxHeightxWidth imageIndex:0];
                check(k.name, s, got, want);
            }
            if (s.c != 4) continue;
            // Statistics of a texture, per channel.
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:2 height:1 mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            d.storageMode = MTLStorageModeShared;
            Tensor mean(4), variance(4), low(4, INFINITY), high(4, -INFINITY);
            for (int c = 0; c < 4; ++c) {
                double m = 0, q = 0;
                const NSUInteger n = s.w * s.h;
                for (NSUInteger i = 0; i < n; ++i) {
                    const float v = x[c * n + i];
                    m += v, q += double(v) * v, low[c] = std::min(low[c], v), high[c] = std::max(high[c], v);
                }
                mean[c] = float(m / n), variance[c] = float(q / n - m / n * m / n);
            }
            auto statistics = [&](MPSUnaryImageKernel *kernel, Tensor &a, Tensor &b) {
                id<MTLTexture> t = [dev newTextureWithDescriptor:d];
                run([&](id<MTLCommandBuffer> cb) { [kernel encodeToCommandBuffer:cb sourceTexture:in.texture destinationTexture:t]; });
                float v[8];
                [t getBytes:v bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
                a.assign(v, v + 4), b.assign(v + 4, v + 8);
            };
            Tensor a, b;
            statistics([[MPSImageStatisticsMean alloc] initWithDevice:dev], a, b);
            check("image mean", s, a, mean);
            statistics([[MPSImageStatisticsMeanAndVariance alloc] initWithDevice:dev], a, b);
            check("image mean (2)", s, a, mean);
            check("image variance", s, b, variance);
            statistics([[MPSImageStatisticsMinAndMax alloc] initWithDevice:dev], a, b);
            check("image minimum", s, a, low);
            check("image maximum", s, b, high);
        }
    }
    printf(bad ? "%d failed\n" : "all passed\n", bad);
    return bad != 0;
}
