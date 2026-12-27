// SPDX-License-Identifier: MIT
// xcrun clang++ -std=c++17 -O2 -fobjc-arc depth_mips_shader_read.mm -framework Metal -framework Foundation -o depth_mips_shader_read
// Clears every level and slice of a depth/stencil pyramid to its own value, then reads and samples each one in a compute shader.
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <initializer_list>
static NSString *const kSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct Args { uint w, h, level, slice; };
constexpr sampler s(coord::normalized, filter::nearest, mip_filter::nearest);
kernel void check(depth2d_array<float> d [[texture(0)]], texture2d_array<uint> st [[texture(1)]], device float4 *out [[buffer(0)]],
                  constant Args &a [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {
    const float2 uv = (float2(p) + 0.5) / float2(a.w, a.h);
    out[p.y * a.w + p.x] = float4(d.read(p, a.slice, a.level), d.sample(s, uv, a.slice, level(a.level)),
                                  st.read(p, a.slice, a.level).x, st.sample(s, uv, a.slice, level(a.level)).x);
})";
struct Args { uint32_t w, h, level, slice; };
int main() { @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> queue = [dev newCommandQueue]; NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"check"] error:&err];
    if (!pso) { printf("no pipeline: %s\n", err.localizedDescription.UTF8String); return 2; }
    int failed = 0;
    for (NSUInteger size : {16, 64, 300}) for (NSUInteger layers : {1, 3}) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:size height:size mipmapped:YES];
        desc.textureType = MTLTextureType2DArray; desc.arrayLength = layers; desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:desc]; if (!tex) { printf("%3lu x%lu refused\n", size, layers); failed++; continue; }
        id<MTLTexture> stencil = [tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        auto depthAt = [](NSUInteger l, NSUInteger s) { return 0.2f + 0.05f * l + 0.013f * s; }; auto stencilAt = [](NSUInteger l, NSUInteger s) { return (uint32_t)(10 + l + 16 * s); };
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger l = 0; l < desc.mipmapLevelCount; l++) for (NSUInteger s = 0; s < layers; s++) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = tex; rp.depthAttachment.level = l; rp.depthAttachment.slice = s; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = depthAt(l, s);
            rp.stencilAttachment.texture = tex; rp.stencilAttachment.level = l; rp.stencilAttachment.slice = s; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionStore; rp.stencilAttachment.clearStencil = stencilAt(l, s);
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding]; }
        [cb commit]; NSUInteger wrong[4] = {}, total = 0; float got[4] = {};
        for (NSUInteger l = 0; l < desc.mipmapLevelCount; l++) for (NSUInteger s = 0; s < layers; s++) {
            const uint32_t w = MAX(1u, (uint32_t)size >> l); Args args = {w, w, (uint32_t)l, (uint32_t)s}; id<MTLBuffer> out = [dev newBufferWithLength:w * w * 16 options:MTLResourceStorageModeShared];
            cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder]; [enc setComputePipelineState:pso]; [enc setTexture:tex atIndex:0]; [enc setTexture:stencil atIndex:1]; [enc setBuffer:out offset:0 atIndex:0]; [enc setBytes:&args length:sizeof args atIndex:1];
            [enc dispatchThreads:MTLSizeMake(w, w, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            const float *v = (const float *)out.contents; for (uint32_t i = 0; i < w * w; i++, total++, v += 4) for (int k = 0; k < 4; k++) if (!(std::fabs(v[k] - (k < 2 ? depthAt(l, s) : (float)stencilAt(l, s))) < 1e-5f)) { wrong[k]++; got[k] = v[k]; } }
        const bool ok = !(wrong[0] | wrong[1] | wrong[2] | wrong[3]); failed += !ok;
        printf("%3lu x%lu, %lu levels: %s, wrong depth read %lu sample %lu, stencil read %lu sample %lu of %lu", size, layers, desc.mipmapLevelCount, ok ? "ok" : "FAIL", wrong[0], wrong[1], wrong[2], wrong[3], total);
        if (ok) printf("\n"); else printf(" (got %g %g %g %g)\n", got[0], got[1], got[2], got[3]); }
    printf("%s\n", failed ? "FAIL" : "PASS"); return failed != 0; } }
