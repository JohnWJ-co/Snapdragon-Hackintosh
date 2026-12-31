// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc random_passes.mm -framework Foundation -framework Metal -o random_passes
// ./random_passes [first seed] [count] [features] [operation limit]
//
// Random off-screen drawing compared with an exact CPU model. Each case mixes render passes, copies and uploads on a
// few textures that later passes sample, which exercises the cache tracking between them.
// Features: d depth, e depth + stencil, b blit, c compute, s shared textures, k discard, p partial load, m several
// command buffers, a sample other textures, u CPU upload. Lower the operation limit to narrow a failing seed down.
#include <initializer_list>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <algorithm>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
struct Rng {
    uint64_t s;
    uint32_t n() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return (uint32_t)(s >> 16);
    }
    int r(int a, int b) { return a + (int)(n() % (uint32_t)(b - a + 1)); }
    bool p(int pct) { return (int)(n() % 100) < pct; }
};
struct Box {
    int x0, y0, x1, y1;
};
// `m` is what the texture must contain, one RGBA8 value per pixel. An R8 texture keeps 255 in the other channels.
struct Tex {
    id<MTLTexture> t;
    int w, h, bpp;
    bool shared, bgra;
    std::vector<uint32_t> m;
};
// A model depth of -9 marks pixels the test must not rely on.
struct Dep {
    id<MTLTexture> t;
    int w, h;
    std::vector<float> m;
};
// Shader arguments. mode bit 0: sample the other texture, bit 1: discard in a pattern.
struct A {
    float box[4], c[4];
    int off[2];
    float z;
    int mode;
};
static id<MTLDevice> D;
static id<MTLRenderPipelineState> ps[3][2];
static id<MTLDepthStencilState> ds[4][2];
static id<MTLComputePipelineState> cp;
static MTLPixelFormat gDF = MTLPixelFormatDepth32Float;
static bool gS = false;
static const MTLPixelFormat fmts[3] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatR8Unorm};
static const char *src = R"(#include <metal_stdlib>
using namespace metal;
struct A { float4 box; float4 col; int2 off; float z; int mode; };
struct O { float4 p [[position]]; };
vertex O v(uint i [[vertex_id]], constant A &a [[buffer(0)]]) {
    return {float4(mix(a.box.xy, a.box.zw, float2(i & 1, i >> 1)), a.z, 1)};
}
fragment float4 f(O o [[stage_in]], constant A &a [[buffer(0)]], texture2d<float> x [[texture(0)]]) {
    const uint2 p = uint2(o.p.xy);
    if ((a.mode & 2) && (((p.x >> 1) ^ (p.y >> 2)) & 1)) discard_fragment();
    if (!(a.mode & 1)) return a.col;
    constexpr sampler s(coord::pixel, filter::nearest, address::clamp_to_edge);
    return x.sample(s, float2(int2(p) + a.off) + 0.5);
}
kernel void k(texture2d<float, access::write> x [[texture(0)]], constant A &a [[buffer(0)]],
              uint2 g [[thread_position_in_grid]]) {
    x.write(a.col, uint2(int2(g) + a.off));
})";
static uint32_t rgba(int r, int g, int b, int a) { return r | g << 8 | b << 16 | (uint32_t)a << 24; }
static Box rnd(Rng &R, int w, int h) {
    int k = R.r(0, 9);
    if (k == 0) return {0, 0, w, h};
    int a = k < 5 ? std::min(48, w) : w, b = k < 5 ? std::min(48, h) : h;
    int rw = R.r(1, a), rh = R.r(1, b), x = R.r(0, w - rw), y = R.r(0, h - rh);
    if (R.p(30)) {
        x &= ~15;
        y &= ~3;
    }
    return {x, y, x + rw, y + rh};
}
// Every operation and every draw has its own generator, so changing one does not change the others.
static Rng sub(uint64_t seed, int a, int b) {
    const uint64_t x = (seed * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)(a + 1) * 0xD1B54A32D192ED03ull) ^
                       ((uint64_t)(b + 7) * 0x94D049BB133111EBull);
    Rng r{x | 1};
    for (int i = 0; i < 5; i++) r.n();
    return r;
}
static int run(uint64_t seed, const char *feat, int limit) {
    auto on = [&](char c) { return strchr(feat, c) != 0; };
    Rng R{seed * 0x9E3779B97F4A7C15ull + 12345};
    for (int i = 0; i < 4; i++) R.n();
    id<MTLCommandQueue> Q = [D newCommandQueue];
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    std::vector<Tex> T;
    std::vector<Dep> Z;
    static const int sz[] = {16, 20, 32, 36, 40, 48, 64, 72, 100, 128, 200, 256, 300, 512, 640, 1024};
    const int nt = R.r(3, 6);
    for (int i = 0; i < nt; i++) {
        Tex t;
        t.w = sz[R.r(0, R.p(70) ? 11 : 15)];
        t.h = sz[R.r(0, R.p(70) ? 11 : 14)];
        int f = R.r(0, 5) == 5 ? 2 : R.r(0, 1);
        t.bpp = f == 2 ? 1 : 4;
        t.bgra = f == 1;
        t.shared = R.p(25) && on('s');
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmts[f]
                                                                                     width:t.w
                                                                                    height:t.h
                                                                                 mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                  (on('c') && R.p(25) ? MTLTextureUsageShaderWrite : 0);
        d.storageMode = t.shared ? MTLStorageModeShared : MTLStorageModePrivate;
        t.t = [D newTextureWithDescriptor:d];
        t.m.assign(t.w * t.h, 0);
        T.push_back(t);
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.colorAttachments[0].texture = t.t;
        r.colorAttachments[0].loadAction = MTLLoadActionClear;
        r.colorAttachments[0].storeAction = MTLStoreActionStore;
        r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        [[cb renderCommandEncoderWithDescriptor:r] endEncoding];
        if (t.bpp == 1)
            for (auto &p : T.back().m) p = rgba(0, 0, 0, 255);
    }
    for (int i = 0; i < 2; i++) {
        Dep z;
        z.w = i ? 1024 : 256;
        z.h = i ? 640 : 256;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:gDF
                                                                                     width:z.w
                                                                                    height:z.h
                                                                                 mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        z.t = [D newTextureWithDescriptor:d];
        z.m.assign(z.w * z.h, 1.f);
        MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
        r.depthAttachment.texture = z.t;
        r.depthAttachment.loadAction = MTLLoadActionClear;
        r.depthAttachment.storeAction = MTLStoreActionStore;
        r.depthAttachment.clearDepth = 1;
        if (gS) {
            r.stencilAttachment.texture = z.t;
            r.stencilAttachment.loadAction = MTLLoadActionClear;
            r.stencilAttachment.storeAction = MTLStoreActionStore;
        }
        [[cb renderCommandEncoderWithDescriptor:r] endEncoding];
        Z.push_back(z);
    }
    const int ops = std::min(limit, R.r(8, 24));
    auto col = [&](const Tex &t, uint32_t c) { return t.bpp == 1 ? (c & 0xff) | 0xff000000u : c; };
    for (int o = 0; o < ops; o++) {
        Rng R = sub(seed, o, 0);
        int kind = R.r(0, 99);
        const int ti = R.r(0, nt - 1);
        Tex &t = T[ti];
        if (kind < 60) {
            const bool full = R.p(35);
            const uint32_t cc = rgba(R.r(0, 255), R.r(0, 255), R.r(0, 255), 255);
            const int zi =
                on('d') && R.p(55) ? (t.w <= 256 && t.h <= 256 ? R.r(0, 1) : (t.w <= 1024 && t.h <= 640 ? 1 : -1)) : -1;
            const bool zc = R.p(50);
            const float zcv = R.p(70) ? 1.f : R.r(0, 1) * 0.5f;
            MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
            r.colorAttachments[0].texture = t.t;
            const bool clr = full || !on('p');
            r.colorAttachments[0].loadAction = clr ? MTLLoadActionClear : MTLLoadActionLoad;
            r.colorAttachments[0].storeAction = MTLStoreActionStore;
            r.colorAttachments[0].clearColor =
                MTLClearColorMake((cc & 255) / 255., (cc >> 8 & 255) / 255., (cc >> 16 & 255) / 255., 1);
            r.renderTargetWidth = t.w;
            r.renderTargetHeight = t.h;
            // With an explicit render size, a clear covers the whole attachment, not only that area.
            if (zi >= 0) {
                r.depthAttachment.texture = Z[zi].t;
                r.depthAttachment.loadAction = zc ? MTLLoadActionClear : MTLLoadActionLoad;
                r.depthAttachment.storeAction = MTLStoreActionStore;
                r.depthAttachment.clearDepth = zcv;
                if (gS) {
                    r.stencilAttachment.texture = Z[zi].t;
                    r.stencilAttachment.loadAction = (seed >> 3) % 3 == 0   ? MTLLoadActionClear
                                                     : (seed >> 3) % 3 == 1 ? MTLLoadActionLoad
                                                     : zc                   ? MTLLoadActionClear
                                                                            : MTLLoadActionLoad;
                    r.stencilAttachment.storeAction = MTLStoreActionStore;
                }
            }
            if (clr) std::fill(t.m.begin(), t.m.end(), col(t, cc));
            Dep *z = zi >= 0 ? &Z[zi] : 0;
            std::vector<char> known;
            if (z && zc)
                for (int y = 0; y < t.h; y++)
                    for (int x = 0; x < t.w; x++) z->m[y * z->w + x] = zcv;
            if (z && zc && (z->w != t.w || z->h != t.h))
                for (int y = 0; y < z->h; y++)
                    for (int x = 0; x < z->w; x++)
                        if (x >= t.w || y >= t.h) z->m[y * z->w + x] = -9; // outside the pass: do not rely on it
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:r];
            const int nd = R.r(1, 9);
            int pi = t.bpp == 1 ? 2 : t.bgra;

            for (int j = 0; j < nd; j++) {
                Rng R = sub(seed, o, j + 1);
                Box b = rnd(R, t.w, t.h);
                const int fn = R.r(0, 3);
                const bool zw = R.p(70);
                const int zz = R.r(0, 16);
                const bool kl = on('k') && R.p(20);
                int si = on('a') && R.p(45) ? R.r(0, nt - 1) : -1;
                if (si == ti) si = -1;
                const uint32_t dc = rgba(R.r(0, 255), R.r(0, 255), R.r(0, 255), 255);
                A a{};
                a.box[0] = 2.f * b.x0 / t.w - 1;
                a.box[1] = 1 - 2.f * b.y0 / t.h;
                a.box[2] = 2.f * b.x1 / t.w - 1;
                a.box[3] = 1 - 2.f * b.y1 / t.h;
                for (int q = 0; q < 4; q++) a.c[q] = (dc >> q * 8 & 255) / 255.f;
                a.z = zz / 16.f;
                a.mode = (si >= 0) | kl << 1;
                const float zf = a.z;
                if (si >= 0) {
                    a.off[0] = R.r(0, T[si].w - 1) - b.x0;
                    a.off[1] = R.r(0, T[si].h - 1) - b.y0;
                }
                Box s = R.p(30) ? rnd(R, t.w, t.h) : Box{0, 0, t.w, t.h};
                // The model must know the old depth everywhere it is tested.
                bool ok = true;
                if (z)
                    for (int y = std::max(b.y0, s.y0); ok && y < std::min(b.y1, s.y1); y++)
                        for (int x = std::max(b.x0, s.x0); x < std::min(b.x1, s.x1); x++)
                            if (z->m[y * z->w + x] < -1) {
                                ok = false;
                                break;
                            }
                if (!ok) continue;
                [e setRenderPipelineState:ps[pi][z != 0]];
                if (z) [e setDepthStencilState:ds[fn][zw]];
                [e setScissorRect:MTLScissorRect{(NSUInteger)s.x0, (NSUInteger)s.y0, (NSUInteger)(s.x1 - s.x0),
                                                 (NSUInteger)(s.y1 - s.y0)}];
                [e setVertexBytes:&a length:sizeof a atIndex:0];
                [e setFragmentBytes:&a length:sizeof a atIndex:0];
                [e setFragmentTexture:si >= 0 ? T[si].t : nil atIndex:0];
                if (si < 0) [e setFragmentTexture:T[(ti + 1) % nt].t atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

                for (int y = std::max(b.y0, s.y0); y < std::min(b.y1, s.y1); y++)
                    for (int x = std::max(b.x0, s.x0); x < std::min(b.x1, s.x1); x++) {
                        if (kl && (((x >> 1) ^ (y >> 2)) & 1)) continue;
                        if (z) {
                            float &q = z->m[y * z->w + x];
                            const bool pass = fn == 0 ? true : fn == 1 ? zf < q : fn == 2 ? zf <= q : zf > q;
                            if (!pass) continue;
                            if (zw) q = zf;
                        }
                        uint32_t c = dc;
                        if (si >= 0) {
                            const Tex &S = T[si];
                            c = S.m[std::clamp(y + a.off[1], 0, S.h - 1) * S.w + std::clamp(x + a.off[0], 0, S.w - 1)];
                        }
                        t.m[y * t.w + x] = col(t, c);
                    }
            }
            [e endEncoding];
        } else if (kind < 75 && on('b')) {
            int si = R.r(0, nt - 1);
            if (si == ti || T[si].t.pixelFormat != t.t.pixelFormat) continue;
            Tex &S = T[si];
            const int w = R.r(1, std::min(S.w, t.w)), h = R.r(1, std::min(S.h, t.h)), sx = R.r(0, S.w - w),
                      sy = R.r(0, S.h - h), dx = R.r(0, t.w - w), dy = R.r(0, t.h - h);
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:S.t
                      sourceSlice:0
                      sourceLevel:0
                     sourceOrigin:MTLOriginMake(sx, sy, 0)
                       sourceSize:MTLSizeMake(w, h, 1)
                        toTexture:t.t
                 destinationSlice:0
                 destinationLevel:0
                destinationOrigin:MTLOriginMake(dx, dy, 0)];
            [b endEncoding];
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) t.m[(dy + y) * t.w + dx + x] = S.m[(sy + y) * S.w + sx + x];
        } else if (kind < 87 && (on('u') || on('b'))) {
            Box b = rnd(R, t.w, t.h);
            const int w = b.x1 - b.x0, h = b.y1 - b.y0, pitch = ((w * t.bpp + 255) & ~255);
            std::vector<uint8_t> px(pitch * h);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const uint32_t c = rgba((x * 7 + o * 31) & 255, (y * 11 + o) & 255, (x + y) & 255, 255);
                    uint8_t *q = &px[y * pitch + x * t.bpp];
                    if (t.bpp == 1)
                        q[0] = c & 255;
                    else {
                        q[0] = t.bgra ? c >> 16 : c;
                        q[1] = c >> 8;
                        q[2] = t.bgra ? c : c >> 16;
                        q[3] = 255;
                    }
                    t.m[(b.y0 + y) * t.w + b.x0 + x] = col(t, c);
                }
            const bool cpu = t.shared && on('u') && R.p(60);
            if (cpu) {
                [cb commit];
                [cb waitUntilCompleted];
                cb = [Q commandBuffer];
                [t.t replaceRegion:MTLRegionMake2D(b.x0, b.y0, w, h)
                       mipmapLevel:0
                         withBytes:px.data()
                       bytesPerRow:pitch];
            } else {
                id<MTLBuffer> B = [D newBufferWithBytes:px.data()
                                                 length:px.size()
                                                options:MTLResourceStorageModeShared];
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e copyFromBuffer:B
                           sourceOffset:0
                      sourceBytesPerRow:pitch
                    sourceBytesPerImage:pitch * h
                             sourceSize:MTLSizeMake(w, h, 1)
                              toTexture:t.t
                       destinationSlice:0
                       destinationLevel:0
                      destinationOrigin:MTLOriginMake(b.x0, b.y0, 0)];
                [e endEncoding];
            }

        } else if (on('c') && (t.t.usage & MTLTextureUsageShaderWrite)) {
            Box b = rnd(R, t.w, t.h);
            const uint32_t dc = rgba(R.r(0, 255), R.r(0, 255), R.r(0, 255), 255);
            A a{};
            for (int q = 0; q < 4; q++) a.c[q] = (dc >> q * 8 & 255) / 255.f;
            a.off[0] = b.x0;
            a.off[1] = b.y0;
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cp];
            [e setTexture:t.t atIndex:0];
            [e setBytes:&a length:sizeof a atIndex:0];
            [e dispatchThreads:MTLSizeMake(b.x1 - b.x0, b.y1 - b.y0, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e endEncoding];
            for (int y = b.y0; y < b.y1; y++)
                for (int x = b.x0; x < b.x1; x++) t.m[y * t.w + x] = col(t, dc);
        }
        if (on('m') && R.p(25)) {
            [cb commit];
            cb = [Q commandBuffer];
        }
    }
    std::vector<id<MTLBuffer>> out;
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    for (auto &t : T) {
        const int pitch = (t.w * t.bpp + 255) & ~255;
        id<MTLBuffer> B = [D newBufferWithLength:pitch * t.h options:MTLResourceStorageModeShared];
        [b copyFromTexture:t.t
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(t.w, t.h, 1)
                            toBuffer:B
                   destinationOffset:0
              destinationBytesPerRow:pitch
            destinationBytesPerImage:pitch * t.h];
        out.push_back(B);
    }
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    int bad = 0;
    if (cb.status != MTLCommandBufferStatusCompleted) {
        printf("seed %llu: command buffer error %s\n", seed, cb.error.description.UTF8String);
        bad = 1;
    }
    for (int i = 0; i < nt; i++) {
        Tex &t = T[i];
        const uint8_t *p = (const uint8_t *)out[i].contents;
        const int pitch = (t.w * t.bpp + 255) & ~255;
        int n = 0;
        Box q{t.w, t.h, 0, 0};
        uint32_t g0 = 0, w0 = 0;
        for (int y = 0; y < t.h; y++)
            for (int x = 0; x < t.w; x++) {
                const uint8_t *c = p + y * pitch + x * t.bpp;
                const uint32_t g = t.bpp == 1 ? rgba(c[0], 0, 0, 255)
                                   : t.bgra   ? rgba(c[2], c[1], c[0], c[3])
                                              : rgba(c[0], c[1], c[2], c[3]),
                               w = t.m[y * t.w + x];
                int d = 0;
                for (int k = 0; k < 4; k++) d = std::max(d, abs((int)(g >> k * 8 & 255) - (int)(w >> k * 8 & 255)));
                if (d > 1) {
                    if (!n) g0 = g, w0 = w;
                    n++;
                    q.x0 = std::min(q.x0, x);
                    q.y0 = std::min(q.y0, y);
                    q.x1 = std::max(q.x1, x);
                    q.y1 = std::max(q.y1, y);
                }
            }
        if (n) {
            bad++;
            printf("seed %llu T%d %dx%d %s%s: %d wrong in %d,%d..%d,%d first got %08x want %08x\n", seed, i, t.w, t.h,
                   t.bpp == 1 ? "r8"
                   : t.bgra   ? "bgra"
                              : "rgba",
                   t.shared ? " shared" : "", n, q.x0, q.y0, q.x1, q.y1, g0, w0);
        }
    }
    return bad;
}
int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, 0, _IONBF, 0);
        const uint64_t s0 = argc > 1 ? strtoull(argv[1], 0, 10) : 1;
        const int n = argc > 2 ? atoi(argv[2]) : 200;
        const char *feat = argc > 3 ? argv[3] : "dbcskpmau";
        const int lim = argc > 4 ? atoi(argv[4]) : 1000;
        if (strchr(feat, 'e')) gDF = MTLPixelFormatDepth32Float_Stencil8, gS = true;
        D = MTLCreateSystemDefaultDevice();
        NSError *e = nil;
        id<MTLLibrary> L = [D newLibraryWithSource:@(src) options:nil error:&e];
        if (!L) {
            printf("%s\n", e.description.UTF8String);
            return 2;
        }
        for (int f = 0; f < 3; f++)
            for (int z = 0; z < 2; z++) {
                MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
                p.vertexFunction = [L newFunctionWithName:@"v"];
                p.fragmentFunction = [L newFunctionWithName:@"f"];
                p.colorAttachments[0].pixelFormat = fmts[f];
                if (z) {
                    p.depthAttachmentPixelFormat = gDF;
                    if (gS) p.stencilAttachmentPixelFormat = gDF;
                }
                ps[f][z] = [D newRenderPipelineStateWithDescriptor:p error:&e];
                if (!ps[f][z]) {
                    printf("%s\n", e.description.UTF8String);
                    return 2;
                }
            }
        const MTLCompareFunction fn[4] = {MTLCompareFunctionAlways, MTLCompareFunctionLess, MTLCompareFunctionLessEqual,
                                          MTLCompareFunctionGreater};
        for (int i = 0; i < 4; i++)
            for (int w = 0; w < 2; w++) {
                MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
                d.depthCompareFunction = fn[i];
                d.depthWriteEnabled = w;
                ds[i][w] = [D newDepthStencilStateWithDescriptor:d];
            }
        cp = [D newComputePipelineStateWithFunction:[L newFunctionWithName:@"k"] error:&e];
        int bad = 0;
        for (int i = 0; i < n; i++) {
            @autoreleasepool {
                bad += run(s0 + i, feat, lim) != 0;
            }
        }
        printf("%s, features %s: %d of %d cases wrong\n", D.name.UTF8String, feat, bad, n);
        return bad != 0;
    }
}
