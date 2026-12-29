// SPDX-License-Identifier: MIT
// xcrun clang++ -std=c++17 -O2 -fobjc-arc argument_table.mm -framework Metal -framework Foundation -o argument_table
// Resources that shaders find through a table in memory, with ids past 32, the way DXMT binds them: the program writes GPU addresses and
// resource ids into a plain buffer and only calls useResource. Every frame has new contents, and most have new textures.
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>
static NSString *const kSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct Table {
    constant float4 *cb [[id(0)]]; sampler s [[id(32)]]; texture2d<float> a [[id(128)]]; ulong pad0 [[id(129)]]; ulong pad1 [[id(130)]];
    texture2d<float> b [[id(131)]]; ulong pad2 [[id(132)]]; device const float4 *buf [[id(134)]]; device float4 *out [[id(136)]];
};
struct V { float4 p [[position]]; float2 uv; float4 c [[flat]]; };
static float2 corner(uint i) { return float2((i << 1) & 2, i & 2); }
vertex V paint_vs(uint i [[vertex_id]]) { V v; v.uv = corner(i); v.p = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1); v.c = 0; return v; }
fragment float4 paint_fs(V v [[stage_in]], constant float4 &c [[buffer(0)]]) { return c + float4(floor(v.p.xy) / 255.0, 0, 0); }
vertex V table_vs(uint i [[vertex_id]], constant Table &t [[buffer(1)]]) {
    V v; v.uv = corner(i); v.p = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1); v.c = t.buf[1] + t.a.read(uint2(3, 5)); return v; }
fragment float4 table_fs(V v [[stage_in]], constant Table &t [[buffer(1)]]) {
    return t.a.sample(t.s, v.uv) * t.cb[0] + t.b.read(uint2(v.p.xy)) * t.cb[1] + t.buf[2] + v.c; }
kernel void table_cs(uint2 p [[thread_position_in_grid]], constant Table &t [[buffer(1)]]) {
    t.out[p.y * 64 + p.x] = t.a.sample(t.s, (float2(p) + 0.5) / 64, level(0)) * t.cb[0] + t.b.read(p) * t.cb[1] + t.buf[2]; }
kernel void pick_cs(uint2 p [[thread_position_in_grid]], constant Table &t [[buffer(1)]]) {
    texture2d<float> x = ((p.x ^ p.y) & 1) ? t.a : t.b; t.out[p.y * 64 + p.x] = x.read(p) + t.buf[p.x & 3]; }
)";
struct Table { uint64_t cb, s, a, pad0, pad1, b, pad2, buf, out; };
typedef float F4[4];
int main(int argc, char **argv) { @autoreleasepool {
    const int frames = argc > 1 ? atoi(argv[1]) : 120; id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> queue = [dev newCommandQueue]; NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err]; if (!lib) { printf("no library: %s\n", err.localizedDescription.UTF8String); return 2; }
    auto render = [&](NSString *v, NSString *f, MTLPixelFormat fmt) { MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new]; d.vertexFunction = [lib newFunctionWithName:v]; d.fragmentFunction = [lib newFunctionWithName:f];
        d.colorAttachments[0].pixelFormat = fmt; id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&err]; if (!p) { printf("no pipeline %s: %s\n", f.UTF8String, err.localizedDescription.UTF8String); exit(2); } return p; };
    auto compute = [&](NSString *n) { id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:n] error:&err]; if (!p) { printf("no pipeline %s: %s\n", n.UTF8String, err.localizedDescription.UTF8String); exit(2); } return p; };
    id<MTLRenderPipelineState> paint = render(@"paint_vs", @"paint_fs", MTLPixelFormatRGBA32Float), draw = render(@"table_vs", @"table_fs", MTLPixelFormatRGBA32Float); id<MTLComputePipelineState> cs = compute(@"table_cs"), pick = compute(@"pick_cs");
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.supportArgumentBuffers = YES; id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
    auto texture = [&](MTLStorageMode m) { MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:64 height:64 mipmapped:NO]; d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = m; return [dev newTextureWithDescriptor:d]; };
    id<MTLTexture> a = nil, b = nil, target = texture(MTLStorageModeShared); size_t wrong[3] = {}, total = 0; float worst = 0;
    for (int n = 0; n < frames; n++) @autoreleasepool {
        if (n % 5 != 1) { a = texture(MTLStorageModePrivate); b = texture(MTLStorageModePrivate); }
        const float k = (n % 97) / 97.0f; const F4 ca = {k, 1 - k, 0.25f, 1}, cb = {0.5f, k * 0.5f, k, 0.125f}; const F4 scale[2] = {{2, 0.5f, 1, 1}, {0.25f, 1, 3, 2}}; const F4 data[4] = {{0, 0, 1, 0}, {k, 2, 0, 1}, {0, k, 4, 8}, {16, 0, k, 0}};
        id<MTLBuffer> scales = [dev newBufferWithBytes:scale length:sizeof scale options:0], buf = [dev newBufferWithBytes:data length:sizeof data options:0], out = [dev newBufferWithLength:2 * 64 * 64 * 16 options:0], tables = [dev newBufferWithLength:4096 options:0];
        Table t = {scales.gpuAddress, smp.gpuResourceID._impl, a.gpuResourceID._impl, ~0ull, 7, b.gpuResourceID._impl, 9, buf.gpuAddress, out.gpuAddress}; memcpy((char *)tables.contents + 256, &t, sizeof t); t.out += 64 * 64 * 16; memcpy((char *)tables.contents + 1024, &t, sizeof t);
        id<MTLCommandBuffer> cmd = [queue commandBuffer]; int i = 0;
        for (id<MTLTexture> x in @[a, b]) { MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; rp.colorAttachments[0].texture = x; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:rp]; [e setRenderPipelineState:paint]; [e setFragmentBytes:i++ ? cb : ca length:16 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding]; }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore; id<MTLResource> used[] = {a, b, scales, buf};
        id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:rp]; [e setRenderPipelineState:draw]; [e useResources:used count:4 usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [e setVertexBuffer:tables offset:256 atIndex:1]; [e setFragmentBuffer:tables offset:256 atIndex:1]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        id<MTLComputeCommandEncoder> c = [cmd computeCommandEncoder]; [c useResources:used count:4 usage:MTLResourceUsageRead]; [c useResource:out usage:MTLResourceUsageWrite];
        [c setComputePipelineState:cs]; [c setBuffer:tables offset:256 atIndex:1]; [c dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [c setComputePipelineState:pick]; [c setBufferOffset:1024 atIndex:1]; [c dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [c endEncoding];
        [cmd commit]; [cmd waitUntilCompleted]; if (cmd.error) { printf("frame %d: %s\n", n, cmd.error.localizedDescription.UTF8String); return 1; }
        static F4 got[64 * 64]; [target getBytes:got bytesPerRow:64 * 16 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0]; const F4 *co = (const F4 *)out.contents;
        for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++, total++) for (int q = 0; q < 4; q++) { const float g = q == 0 ? x / 255.0f : q == 1 ? y / 255.0f : 0, g35 = q == 0 ? 3 / 255.0f : q == 1 ? 5 / 255.0f : 0; const int at = y * 64 + x;
            const float base = (ca[q] + g) * scale[0][q] + (cb[q] + g) * scale[1][q] + data[2][q], want[3] = {base + data[1][q] + ca[q] + g35, base, (((x ^ y) & 1) ? ca[q] : cb[q]) + g + data[x & 3][q]}, have[3] = {got[at][q], co[at][q], co[64 * 64 + at][q]};
            for (int j = 0; j < 3; j++) { const float d = __builtin_fabsf(have[j] - want[j]); if (!(d < 1e-3f)) { if (wrong[j]++ < 2) printf("frame %d test %d at %d,%d.%d: %g, not %g\n", n, j, x, y, q, have[j], want[j]); } else if (d > worst) worst = d; } }
    }
    const bool ok = !(wrong[0] | wrong[1] | wrong[2]); printf("%s: %d frames, %zu pixels each, wrong: draw %zu, compute %zu, picked texture %zu; largest error %g\n", ok ? "PASS" : "FAIL", frames, total, wrong[0], wrong[1], wrong[2], worst); return !ok; } }
