// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc framebuffer_fetch_order.mm -framework Foundation -framework Metal \
//     -o framebuffer_fetch_order
// ./framebuffer_fetch_order [rounds]     WS=1 takes the code paths that the bundle uses only for WindowServer
//
// Programmable blending must see every earlier fragment of the same pixel, in order. Twelve full-size quads each add
// 1/255 to the color they read back, so every channel of every pixel must end up at exactly 12.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cstdio>

static constexpr int kLayers = 12;
static NSString *const kSource = @R"(#include <metal_stdlib>
using namespace metal;
vertex float4 fullscreen(uint v [[vertex_id]]) {
    const float2 corners[6] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    return float4(corners[v % 6], 0, 1);
}
fragment float4 add(float4 d [[color(0)]]) { return d + 1.0 / 255.0; }
fragment float4 read(float4 p [[position]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(p.xy)); })";

int main(int argc, char **argv) {
    @autoreleasepool {
        if (getenv("WS")) setprogname("WindowServer");
        const int rounds = argc > 1 ? atoi(argv[1]) : 10;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) {
            fprintf(stderr, "library: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [library newFunctionWithName:@"fullscreen"];
        p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        p.fragmentFunction = [library newFunctionWithName:@"add"];
        id<MTLRenderPipelineState> add = [device newRenderPipelineStateWithDescriptor:p error:&error];
        p.fragmentFunction = [library newFunctionWithName:@"read"];
        id<MTLRenderPipelineState> read = [device newRenderPipelineStateWithDescriptor:p error:&error];
        if (!add || !read) {
            fprintf(stderr, "setup: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const int sizes[][2] = {{360, 152}, {180, 76}, {1024, 512}, {64, 64}};
        const char *names[] = {"one draw", "one draw per layer", "one draw after a pass that samples the target"};
        int failures = 0;
        for (int variant = 0; variant < 3; variant++) {
            int badImages = 0, images = 0, low = 255, high = 0;
            long badPixels = 0;
            for (int n = 0; n < rounds * 4; n++) {
                @autoreleasepool {
                    const NSUInteger w = sizes[n % 4][0], h = sizes[n % 4][1], pitch = w * 4;
                    MTLTextureDescriptor *td =
                        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:w
                                                                          height:h
                                                                       mipmapped:NO];
                    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    td.storageMode = MTLStorageModePrivate;
                    id<MTLTexture> target = [device newTextureWithDescriptor:td],
                                   other = [device newTextureWithDescriptor:td];
                    id<MTLBuffer> out = [device newBufferWithLength:pitch * h options:MTLResourceStorageModeShared];
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    auto begin = [&](id<MTLTexture> t, double clear) {
                        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                        rp.colorAttachments[0].texture = t;
                        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                        rp.colorAttachments[0].clearColor = MTLClearColorMake(clear, clear, clear, clear);
                        return [cb renderCommandEncoderWithDescriptor:rp];
                    };
                    if (variant == 2) {
                        [begin(target, 1) endEncoding];
                        id<MTLRenderCommandEncoder> e = begin(other, 0);
                        [e setRenderPipelineState:read];
                        [e setFragmentTexture:target atIndex:0];
                        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        [e endEncoding];
                    }
                    id<MTLRenderCommandEncoder> e = begin(target, 0);
                    [e setRenderPipelineState:add];
                    const int draws = variant == 1 ? kLayers : 1;
                    for (int i = 0; i < draws; i++)
                        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 * kLayers / draws];
                    [e endEncoding];
                    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                    [b copyFromTexture:target
                                     sourceSlice:0
                                     sourceLevel:0
                                    sourceOrigin:MTLOriginMake(0, 0, 0)
                                      sourceSize:MTLSizeMake(w, h, 1)
                                        toBuffer:out
                               destinationOffset:0
                          destinationBytesPerRow:pitch
                        destinationBytesPerImage:pitch * h];
                    [b endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    long wrong = cb.error != nil;
                    auto *px = static_cast<const uint8_t *>(out.contents);
                    for (NSUInteger i = 0; i < pitch * h; i++) {
                        wrong += px[i] != kLayers;
                        low = std::min<int>(low, px[i]);
                        high = std::max<int>(high, px[i]);
                    }
                    images++;
                    badImages += wrong != 0;
                    badPixels += wrong / 4;
                }
            }
            printf("%-46s %d of %d images wrong, %ld pixels, values %d..%d\n", names[variant], badImages, images,
                   badPixels, low, high);
            failures += badImages;
        }
        return failures != 0;
    }
}
