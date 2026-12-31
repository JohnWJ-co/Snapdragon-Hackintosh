// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc transient_sizes.mm -framework Foundation -framework Metal -o transient_sizes
// ./transient_sizes [frames]     WS=1 takes the code paths that the bundle uses only for WindowServer
//
// Memoryless color attachments whose size is new in every pass, as CoreAnimation makes them while windows scale. One
// draw writes them and the next one reads them back with framebuffer fetch; a pass has one or two of them, and several
// command buffers are in flight. The result is compared with the values that were written. Then it prints how long the
// CPU takes to create one such texture: about 2 us on an M4 Pro at every size.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <vector>

static NSString *const kSource = @R"(#include <metal_stdlib>
using namespace metal;
struct Two { float4 a [[color(0)]]; float4 b [[color(1)]]; };
struct Three { float4 a [[color(0)]]; float4 b [[color(1)]]; float4 c [[color(2)]]; };
vertex float4 screen(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }
fragment Two write2(float4 p [[position]], constant float4 *k [[buffer(0)]]) {
    return {0, k[0] + float4(fract(p.x / 64), 0, 0, 0)};
}
fragment Three write3(float4 p [[position]], constant float4 *k [[buffer(0)]]) {
    return {0, k[0] + float4(fract(p.x / 64), 0, 0, 0), k[1] + float4(0, fract(p.y / 64), 0, 0)};
}
fragment Two read2(Two in) { return {float4(in.b.xyz, 1), in.b}; }
fragment Three read3(Three in) { return {float4(in.b.x, in.c.y, in.b.z + in.c.z, 1), in.b, in.c}; })";

struct Case {
    id<MTLBuffer> pixels;
    int width, height, attachments;
    float k[8];
};

static id<MTLTexture> target(id<MTLDevice> device, MTLPixelFormat format, int width, int height, MTLStorageMode mode) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = mode;
    return [device newTextureWithDescriptor:d];
}

static double threadMicroseconds() {
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (getenv("WS")) setprogname("WindowServer");
        const int frames = argc > 1 ? atoi(argv[1]) : 24;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) {
            fprintf(stderr, "library: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        id<MTLRenderPipelineState> pipelines[4];
        NSString *const names[4] = {@"write2", @"read2", @"write3", @"read3"};
        for (int i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
            d.vertexFunction = [library newFunctionWithName:@"screen"];
            d.fragmentFunction = [library newFunctionWithName:names[i]];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
            for (int a = 1; a < 2 + i / 2; ++a) d.colorAttachments[a].pixelFormat = MTLPixelFormatRGBA16Float;
            pipelines[i] = [device newRenderPipelineStateWithDescriptor:d error:&error];
            if (!pipelines[i]) {
                fprintf(stderr, "%s: %s\n", names[i].UTF8String, error.localizedDescription.UTF8String);
                return 2;
            }
        }

        std::vector<Case> cases;
        std::vector<id<MTLCommandBuffer>> buffers;
        for (int f = 0; f < frames; ++f) {
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                for (int j = 0; j < 5; ++j) {
                    Case c{nil, 16 + (f * 53 + j * 211) % 1500, 16 + (f * 37 + j * 97) % 900, (f + j) % 3 ? 3 : 2, {}};
                    for (int i = 0; i < 8; ++i) c.k[i] = float((f * 7 + j * 3 + i) % 16) / 4;
                    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    id<MTLTexture> color =
                        target(device, MTLPixelFormatRGBA32Float, c.width, c.height, MTLStorageModePrivate);
                    pass.colorAttachments[0].texture = color;
                    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    for (int a = 1; a < c.attachments; ++a) {
                        pass.colorAttachments[a].texture =
                            target(device, MTLPixelFormatRGBA16Float, c.width, c.height, MTLStorageModeMemoryless);
                        pass.colorAttachments[a].loadAction = MTLLoadActionDontCare;
                        pass.colorAttachments[a].storeAction = MTLStoreActionDontCare;
                    }
                    id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
                    [render setFragmentBytes:c.k length:sizeof c.k atIndex:0];
                    for (int step = 0; step < 2; ++step) {
                        [render setRenderPipelineState:pipelines[(c.attachments - 2) * 2 + step]];
                        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [render endEncoding];
                    c.pixels = [device newBufferWithLength:NSUInteger(c.width) * 16 * c.height
                                                   options:MTLResourceStorageModeShared];
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                    [blit copyFromTexture:color
                                     sourceSlice:0
                                     sourceLevel:0
                                    sourceOrigin:MTLOriginMake(0, 0, 0)
                                      sourceSize:MTLSizeMake(c.width, c.height, 1)
                                        toBuffer:c.pixels
                               destinationOffset:0
                          destinationBytesPerRow:c.width * 16
                        destinationBytesPerImage:0];
                    [blit endEncoding];
                    cases.push_back(c);
                }
                [cb commit];
                buffers.push_back(cb);
            }
        }
        int bad = 0;
        for (id<MTLCommandBuffer> cb : buffers) {
            [cb waitUntilCompleted];
            if (cb.error) {
                printf("command buffer: %s\n", cb.error.localizedDescription.UTF8String);
                ++bad;
            }
        }
        for (const Case &c : cases) {
            const float *pixels = (const float *)c.pixels.contents;
            int wrong = 0;
            for (int y = 0; y < c.height; y += 7) {
                for (int x = 0; x < c.width; x += 5) {
                    const float *got = pixels + (y * c.width + x) * 4;
                    const float fx = fmodf((x + 0.5f) / 64, 1), fy = fmodf((y + 0.5f) / 64, 1);
                    const bool three = c.attachments == 3;
                    const float want[3] = {c.k[0] + fx, three ? c.k[5] + fy : c.k[1], three ? c.k[2] + c.k[6] : c.k[2]};
                    for (int i = 0; i < 3; ++i) wrong += !(fabsf(got[i] - want[i]) <= 0.01f);
                }
            }
            if (wrong) printf("%dx%d with %d attachments: %d wrong values\n", c.width, c.height, c.attachments, wrong);
            bad += wrong != 0;
        }
        printf("%s: %zu passes, %d wrong\n", device.name.UTF8String, cases.size(), bad);
        cases.clear();
        buffers.clear();

        const int sizes[][2] = {{600, 500}, {1440, 900}, {2000, 1300}, {2900, 1800}};
        for (const auto &s : sizes) {
            double us = 0;
            const int count = 30;
            for (int i = 0; i < count; ++i) {
                @autoreleasepool {
                    const double start = threadMicroseconds();
                    id<MTLTexture> t =
                        target(device, MTLPixelFormatRGBA16Float, s[0] - i, s[1], MTLStorageModeMemoryless);
                    us += threadMicroseconds() - start;
                    if (!t) return 1;
                }
            }
            printf("new memoryless texture near %dx%d: %.1f us\n", s[0], s[1], us / count);
        }
        return bad != 0;
    }
}
