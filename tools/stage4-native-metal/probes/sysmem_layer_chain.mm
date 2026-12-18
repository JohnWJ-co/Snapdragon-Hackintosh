// SPDX-License-Identifier: MIT
// clang++ -std=c++17 -fobjc-arc -framework Metal -framework Foundation sysmem_layer_chain.mm -o layers
// Encode one 2D pass, then two layered 3D passes. No compute, blit or sync between the writers.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr unsigned N = 32;
static uint32_t voxel(unsigned t, unsigned x, unsigned y, unsigned z) {
    unsigned r = (19*x + 3*y + 29*z + 421*t + 7) & 1023;
    unsigned g = (11*x + 23*y + 5*z + 619*t + 51) & 1023;
    unsigned b = (7*x + 13*y + 31*z + 257*t + 17) & 1023;
    return r | (g << 10) | (b << 20) | (((x + 2*y + z + t) & 3) << 30);
}
static bool matches(uint32_t a, uint32_t b) {
    for (unsigned shift = 0; shift < 30; shift += 10)
        if (abs(int((a >> shift) & 1023) - int((b >> shift) & 1023)) > 1) return false;
    return (a >> 30) == (b >> 30);
}

#ifdef CPU_ONLY
int main() {
    for (unsigned z = 0; z < N; ++z) for (unsigned y = 0; y < N; ++y) for (unsigned x = 0; x < N; ++x) {
        uint32_t v = voxel(0,x,y,z);
        if (!matches(v,v) || matches(v,voxel(1,x,y,z)) || (z && matches(v,voxel(0,x,y,0)))) return 1;
    }
    puts("CPU reference distinguishes targets and missing layers");
}
#else
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
constexpr unsigned Row = 256, Slice = Row * N;

static const char *shader = R"MSL(
#include <metal_stdlib>
using namespace metal;
vertex float4 screen(uint id [[vertex_id]]) {
    return float4(id == 1 ? 3.f : -1.f, id == 2 ? 3.f : -1.f, 0.f, 1.f);
}
fragment float4 solid() { return float4(1.f); }
struct Out {
    float4 pos [[position]];
    uint layer [[render_target_array_index]];
    uint z [[flat]];
};
vertex Out layered(uint i [[vertex_id]], uint z [[instance_id]]) {
    Out v;
    v.pos = float4((i & 1u) ? 1.f : -1.f, (i & 2u) ? 1.f : -1.f, 0.f, 1.f);
    v.layer = v.z = z;
    return v;
}
fragment float4 fillLayer(Out v [[stage_in]], constant uint &t [[buffer(0)]]) {
    uint x = uint(v.pos.x), y = uint(v.pos.y), z = v.z;
    uint r = (19u*x + 3u*y + 29u*z + 421u*t + 7u) & 1023u;
    uint g = (11u*x + 23u*y + 5u*z + 619u*t + 51u) & 1023u;
    uint b = (7u*x + 13u*y + 31u*z + 257u*t + 17u) & 1023u;
    return float4(r,g,b,(x + 2u*y + z + t) & 3u) / float4(1023.f,1023.f,1023.f,3.f);
}
)MSL";

static int fail(const char *step, NSError *e = nil) {
    fprintf(stderr, "%s: %s\n", step, e ? e.localizedDescription.UTF8String : "unavailable");
    return 2;
}
int main() {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [d newCommandQueue];
        if (!queue) return fail("queue");
        NSError *err = nil;
        auto lib = [d newLibraryWithSource:[NSString stringWithUTF8String:shader] options:nil error:&err];
        if (!lib) return fail("shader", err);
        auto cb = [queue commandBuffer];
        id<MTLTexture> tex[3] = {};
        id<MTLBuffer> data[2] = {};
        id<MTLRenderPipelineState> pso[2] = {};
        for (unsigned i = 0; i < 2; ++i) {
            auto pd = [MTLRenderPipelineDescriptor new];
            pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
            pd.vertexFunction = [lib newFunctionWithName:(i ? @"layered" : @"screen")];
            pd.fragmentFunction = [lib newFunctionWithName:(i ? @"fillLayer" : @"solid")];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGB10A2Unorm;
            pso[i] = [d newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pso[i]) return fail("pipeline", err);
        }
        for (unsigned i = 0; i < 3; ++i) {
            auto td = [MTLTextureDescriptor new];
            td.pixelFormat = MTLPixelFormatRGB10A2Unorm;
            td.textureType = i ? MTLTextureType3D : MTLTextureType2D;
            td.width = td.height = N;
            td.depth = i ? N : 1;
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            tex[i] = [d newTextureWithDescriptor:td];
            if (!tex[i]) return fail("texture");
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.renderTargetArrayLength = i ? N : 1;
            auto a = pass.colorAttachments[0];
            a.texture = tex[i];
            a.loadAction = i ? MTLLoadActionDontCare : MTLLoadActionClear;
            a.storeAction = i ? MTLStoreActionUnknown : MTLStoreActionStore;
            auto e = [cb renderCommandEncoderWithDescriptor:pass];
            if (!e) return fail("render encoder");
            [e setRenderPipelineState:pso[i != 0]];
            if (i) {
                unsigned t = i - 1;
                [e setFragmentBytes:&t length:sizeof(t) atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:N];
                [e setColorStoreAction:MTLStoreActionStore atIndex:0];
            } else {
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [e endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return fail("render", cb.error);
        cb = [queue commandBuffer];
        auto blit = [cb blitCommandEncoder];
        if (!blit) return fail("blit");
        for (unsigned t = 0; t < 2; ++t) {
            data[t] = [d newBufferWithLength:Slice*N options:MTLResourceStorageModeShared];
            if (!data[t].contents) return fail("readback");
            memset(data[t].contents, 0xcd, Slice*N);
            [blit copyFromTexture:tex[t+1] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                       sourceSize:MTLSizeMake(N,N,N) toBuffer:data[t] destinationOffset:0
              destinationBytesPerRow:Row destinationBytesPerImage:Slice];
        }
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return fail("readback", cb.error);
        unsigned errors = 0;
        for (unsigned t = 0; t < 2; ++t) {
            auto words = static_cast<const uint32_t *>(data[t].contents);
            unsigned bad = 0, planes = 0;
            for (unsigned z = 0; z < N; ++z) {
                unsigned before = bad;
                for (unsigned y = 0; y < N; ++y) for (unsigned x = 0; x < N; ++x)
                    bad += !matches(words[(z*Slice + y*Row)/4 + x], voxel(t,x,y,z));
                planes += bad != before;
            }
            printf("target=%u bad_voxels=%u/%u bad_planes=%u/%u\n", t, bad, N*N*N, planes, N);
            errors += bad;
        }
        return errors ? 1 : 0;
    }
}
#endif
