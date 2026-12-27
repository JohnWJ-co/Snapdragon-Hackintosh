// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc depth_reuse.mm -framework Foundation -framework Metal -o depth_reuse
//
// A depth buffer that is loaded again must be tested as it is, not as an earlier pass left it. Pass 1 stores near
// depth, pass 2 changes part of the buffer (another size, a scissor, a clear or a copy), pass 3 draws in between and
// must appear exactly where pass 2 made the depth far.
#include <initializer_list>
#include <math.h>
#include <stdio.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static id<MTLDevice> D;
static id<MTLCommandQueue> Q;
static id<MTLLibrary> L;
static id<MTLRenderPipelineState> P[2];
static const MTLPixelFormat DF[2] = {MTLPixelFormatDepth32Float, MTLPixelFormatDepth32Float_Stencil8};
static id<MTLTexture> tex(MTLPixelFormat f, int w, int h) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    return [D newTextureWithDescriptor:d];
}
static id<MTLDepthStencilState> ds(MTLCompareFunction c, bool w) {
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = c;
    d.depthWriteEnabled = w;
    return [D newDepthStencilStateWithDescriptor:d];
}
struct Draw {
    MTLCompareFunction c;
    bool write;
    float z;
    MTLScissorRect s;
};
static void pass(id<MTLCommandBuffer> cb, id<MTLTexture> color, id<MTLTexture> depth, int k, bool clear, int rw, int rh,
                 const Draw *d, int n, float red) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    if (color) {
        r.colorAttachments[0].texture = color;
        r.colorAttachments[0].loadAction = MTLLoadActionClear;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    r.depthAttachment.texture = depth;
    r.depthAttachment.loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    r.depthAttachment.storeAction = MTLStoreActionStore;
    r.depthAttachment.clearDepth = 1;
    if (k) {
        r.stencilAttachment.texture = depth;
        r.stencilAttachment.loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
        r.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    if (rw) {
        r.renderTargetWidth = rw;
        r.renderTargetHeight = rh;
    }
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:r];
    [e setRenderPipelineState:P[k]];
    for (int i = 0; i < n; i++) {
        [e setDepthStencilState:ds(d[i].c, d[i].write)];
        if (d[i].s.width) [e setScissorRect:d[i].s];
        const float a[2] = {d[i].z, red};
        [e setVertexBytes:a length:8 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
}
int main() {
    @autoreleasepool {
        D = MTLCreateSystemDefaultDevice();
        Q = [D newCommandQueue];
        NSError *e = nil;
        printf("device %s\n", D.name.UTF8String);
        L = [D newLibraryWithSource:
                   @"#include <metal_stdlib>\nusing namespace metal;struct O{float4 p [[position]];float r;};\n"
                    "vertex O v(uint i [[vertex_id]],constant float2 &a [[buffer(0)]]){O o;float2 "
                    "p=float2(i&1,i>>1);o.p=float4(p*2-1,a.x,1);o.r=a.y;return o;}\n"
                    "fragment float4 f(O o [[stage_in]]){return float4(o.r,0,0,1);}"
                            options:nil
                              error:&e];
        for (int k = 0; k < 2; k++) {
            MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
            p.vertexFunction = [L newFunctionWithName:@"v"];
            p.fragmentFunction = [L newFunctionWithName:@"f"];
            p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            p.depthAttachmentPixelFormat = DF[k];
            if (k) p.stencilAttachmentPixelFormat = DF[k];
            P[k] = [D newRenderPipelineStateWithDescriptor:p error:&e];
            if (!P[k]) {
                printf("%s\n", e.description.UTF8String);
                return 2;
            }
        }
        const int S = 512, H = 256;
        int bad = 0;
        const char *names[] = {"same size, far quad",       "smaller target",
                               "smaller renderTargetWidth", "larger target",
                               "far quad in scissor",       "clear on smaller target",
                               "copy into depth",           "smaller target, separate command buffers"};
        for (int k = 0; k < 2; k++)
            for (int c = 0; c < 8; c++) @autoreleasepool {
                    id<MTLTexture> big = tex(MTLPixelFormatBGRA8Unorm, S, S), z = tex(DF[k], S, S),
                                   other = tex(DF[k], S, S);
                    id<MTLTexture> small = tex(MTLPixelFormatBGRA8Unorm, H, H);
                    const bool full = c == 0 || c == 3 || c == 6;
                    const int fw = full ? S : H;
                    bool split = c == 7;
                    id<MTLCommandBuffer> cb = [Q commandBuffer];
                    auto cut = [&] {
                        if (split) {
                            [cb commit];
                            cb = [Q commandBuffer];
                        }
                    };
                    const Draw near = {MTLCompareFunctionLess, true, 0.1f},
                               farq = {MTLCompareFunctionAlways, true, 0.9f},
                               mid = {MTLCompareFunctionLessEqual, true, 0.5f};
                    if (c == 3)
                        pass(cb, small, z, k, true, 0, 0, &near, 1, 0.2f);
                    else
                        pass(cb, big, z, k, true, 0, 0, &near, 1, 0.2f);
                    cut();
                    if (c == 0)
                        pass(cb, big, z, k, false, 0, 0, &farq, 1, 0.3f);
                    else if (c == 1 || c == 7)
                        pass(cb, small, z, k, false, 0, 0, &farq, 1, 0.3f);
                    else if (c == 2)
                        pass(cb, big, z, k, false, H, H, &farq, 1, 0.3f);
                    else if (c == 3)
                        pass(cb, big, z, k, false, 0, 0, &farq, 1, 0.3f);
                    else if (c == 4) {
                        Draw q = farq;
                        q.s = MTLScissorRect{0, 0, (NSUInteger)H, (NSUInteger)H};
                        pass(cb, big, z, k, false, 0, 0, &q, 1, 0.3f);
                    } else if (c == 5)
                        pass(cb, small, z, k, true, 0, 0, nullptr, 0, 0);
                    else {
                        pass(cb, big, other, k, true, 0, 0, &farq, 1, 0.3f);
                        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                        [b copyFromTexture:other toTexture:z];
                        [b endEncoding];
                    }
                    cut();
                    id<MTLTexture> out = c == 3 ? small : big;
                    const int os = c == 3 ? H : S;
                    pass(cb, out, z, k, false, 0, 0, &mid, 1, 1.0f);
                    id<MTLBuffer> rb = [D newBufferWithLength:os * os * 4 options:MTLResourceStorageModeShared];
                    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                    [b copyFromTexture:out
                                     sourceSlice:0
                                     sourceLevel:0
                                    sourceOrigin:MTLOriginMake(0, 0, 0)
                                      sourceSize:MTLSizeMake(os, os, 1)
                                        toBuffer:rb
                               destinationOffset:0
                          destinationBytesPerRow:os * 4
                        destinationBytesPerImage:os * os * 4];
                    [b endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    const uint8_t *p = (const uint8_t *)rb.contents;
                    int miss = 0, extra = 0;
                    for (int y = 0; y < os; y++)
                        for (int x = 0; x < os; x++) {
                            const bool want = x < fw && y < fw, got = p[(y * os + x) * 4 + 2] > 200;
                            miss += want && !got;
                            extra += !want && got;
                        }
                    // Clearing with a smaller target may reset the whole attachment or only the render area; count
                    // misses only.
                    if (c == 5) extra = 0;
                    printf("%-10s %-40s missing %6d extra %6d %s\n", k ? "D32FS8" : "D32F", names[c], miss, extra,
                           miss || extra ? "BAD" : "ok");
                    bad += miss || extra;
                }
        printf("%d cases wrong\n", bad);
        return bad != 0;
    }
}
