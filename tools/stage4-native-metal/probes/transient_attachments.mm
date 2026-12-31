// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc transient_attachments.mm -framework Foundation -framework Metal \
//     -o transient_attachments
// ./transient_attachments [cases] [seed]     WS=1 takes the code paths that the bundle uses only for WindowServer
//
// Random passes with memoryless color attachments that are written, blended, read back with framebuffer fetch or left
// unused, compared with a CPU model at 144 points. The driver may drop an attachment that nothing reads, but the ones
// that are kept must not change.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <vector>

static NSString *const kSource = @R"(#include <metal_stdlib>
using namespace metal;
struct Two { float4 a [[color(0)]]; float4 b [[color(1)]]; };
struct Three { float4 a [[color(0)]]; float4 b [[color(1)]]; float4 c [[color(2)]]; };
vertex float4 screen(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }
fragment float4 write0(constant float4 &k [[buffer(0)]]) { return k.xxxx; }
fragment Two write01(constant float4 &k [[buffer(0)]]) { return {k.xxxx, k.yyyy}; }
fragment Three write012(constant float4 &k [[buffer(0)]]) { return {k.xxxx, k.yyyy, k.zzzz}; }
fragment float4 read0(float4 a [[color(0)]], constant float4 &k [[buffer(0)]]) { return a + k.xxxx; }
fragment float4 read1(float4 b [[color(1)]], constant float4 &k [[buffer(0)]]) { return b + k.xxxx; }
fragment float4 read2(float4 c [[color(2)]], constant float4 &k [[buffer(0)]]) { return c + k.xxxx; }
fragment Two read01(float4 a [[color(0)]], float4 b [[color(1)]], constant float4 &k [[buffer(0)]]) {
    return {a + b, b + k.yyyy};
})";

typedef std::array<float, 3> Pixel;
struct Shader {
    NSString *name;
    int attachments; // color attachments the shader mentions
    unsigned reads;  // bit per attachment read with framebuffer fetch
    unsigned mask;   // bit per attachment with a non-zero write mask
    Pixel (*model)(const Pixel &in, const float *k);
};
static Pixel constants(const Pixel &, const float *k) { return {k[0], k[1], k[2]}; }
static const Shader kShaders[] = {
    {@"write0", 1, 0, 1, constants},
    {@"write01", 2, 0, 3, constants},
    {@"write01", 2, 0, 1, constants},
    {@"write012", 3, 0, 7, constants},
    {@"write012", 3, 0, 5, constants},
    {@"write012", 3, 0, 1, constants},
    {@"read0", 1, 1, 1, [](const Pixel &in, const float *k) { return Pixel{in[0] + k[0]}; }},
    {@"read1", 2, 2, 1, [](const Pixel &in, const float *k) { return Pixel{in[1] + k[0]}; }},
    {@"read2", 3, 4, 1, [](const Pixel &in, const float *k) { return Pixel{in[2] + k[0]}; }},
    {@"read01", 2, 3, 3, [](const Pixel &in, const float *k) { return Pixel{in[0] + in[1], in[1] + k[1]}; }},
    {@"read01", 2, 3, 1, [](const Pixel &in, const float *k) { return Pixel{in[0] + in[1], in[1] + k[1]}; }},
};
static constexpr int kShaderCount = sizeof kShaders / sizeof *kShaders, kSide = 12;

int main(int argc, char **argv) {
    @autoreleasepool {
        if (getenv("WS")) setprogname("WindowServer");
        const int cases = argc > 1 ? atoi(argv[1]) : 200, seed = argc > 2 ? atoi(argv[2]) : 1;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (![[(id)device valueForKey:@"supportsMemorylessRenderTargets"] boolValue]) {
            printf("%s does not report memoryless render targets\n", device.name.UTF8String);
            return 2;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) {
            fprintf(stderr, "library: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        std::map<int, id<MTLRenderPipelineState>> pipelines;
        auto pipeline = [&](int shader, int attachments, bool blend) {
            __strong id<MTLRenderPipelineState> &state = pipelines[shader * 100 + attachments * 10 + blend];
            if (state) return state;
            MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
            p.vertexFunction = [library newFunctionWithName:@"screen"];
            p.fragmentFunction = [library newFunctionWithName:kShaders[shader].name];
            for (int i = 0; i < attachments; i++) {
                MTLRenderPipelineColorAttachmentDescriptor *a = p.colorAttachments[i];
                a.pixelFormat = MTLPixelFormatRGBA16Float;
                a.writeMask = kShaders[shader].mask >> i & 1 ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
                a.blendingEnabled = blend && i;
                a.sourceRGBBlendFactor = a.destinationRGBBlendFactor = MTLBlendFactorOne;
                a.sourceAlphaBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOne;
            }
            state = [device newRenderPipelineStateWithDescriptor:p error:&error];
            return state;
        };
        std::mt19937 rng(seed);
        auto below = [&](int n) { return int(rng() % n); };
        int bad = 0, transients = 0;
        long points = 0;
        for (int n = 0; n < cases; n++) {
            @autoreleasepool {
                const bool big = below(6) == 0;
                const int w = big ? 1200 + below(1745) : 17 + below(500), h = big ? 800 + below(1041) : 17 + below(400);
                auto texture = [&](MTLStorageMode mode) {
                    MTLTextureDescriptor *t =
                        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                           width:w
                                                                          height:h
                                                                       mipmapped:NO];
                    t.usage = MTLTextureUsageRenderTarget;
                    t.storageMode = mode;
                    return [device newTextureWithDescriptor:t];
                };
                id<MTLTexture> stored[3], memoryless[3];
                for (int i = 0; i < 3; i++) {
                    stored[i] = texture(MTLStorageModePrivate);
                    memoryless[i] = texture(MTLStorageModeMemoryless);
                }
                int px[kSide], py[kSide];
                for (int i = 0; i < kSide; i++) {
                    px[i] = i == 0 ? 0 : i == 1 ? w - 1 : below(w);
                    py[i] = i == 0 ? 0 : i == 1 ? h - 1 : below(h);
                }
                std::vector<Pixel> kept(kSide * kSide);
                bool written[3] = {};
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                for (int pass = 1 + below(8); pass > 0; pass--) {
                    const int attachments = 1 + below(3);
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                    std::vector<Pixel> now = kept;
                    bool transient[3] = {}, defined[3] = {};
                    for (int i = 0; i < attachments; i++) {
                        MTLRenderPassColorAttachmentDescriptor *a = rp.colorAttachments[i];
                        transient[i] = i && below(3);
                        transients += transient[i];
                        a.texture = transient[i] ? memoryless[i] : stored[i];
                        a.storeAction = transient[i] ? MTLStoreActionDontCare : MTLStoreActionStore;
                        const bool clear = transient[i] ? !below(4) : !written[i] || !below(4);
                        a.loadAction = clear          ? MTLLoadActionClear
                                       : transient[i] ? MTLLoadActionDontCare
                                                      : MTLLoadActionLoad;
                        defined[i] = clear || !transient[i];
                        const float value = below(16);
                        a.clearColor = MTLClearColorMake(value, value, value, value);
                        if (clear)
                            for (Pixel &p : now) p[i] = value;
                    }
                    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                    for (int draw = 1 + below(6); draw > 0; draw--) {
                        const int which = below(kShaderCount);
                        const Shader &s = kShaders[which];
                        // Undefined contents may not be read, and have to be overwritten as a whole.
                        bool usable = s.attachments <= attachments, whole = below(2), blend = !s.reads && below(2);
                        for (int i = 0; i < 3; i++) {
                            if ((s.reads >> i & 1) && !defined[i]) usable = false;
                            if ((s.mask >> i & 1) && !defined[i]) whole = true, blend = false;
                        }
                        if (!usable) continue;
                        MTLScissorRect r = {0, 0, NSUInteger(w), NSUInteger(h)};
                        if (!whole) {
                            r.x = below(w), r.y = below(h);
                            r.width = 1 + below(w - int(r.x)), r.height = 1 + below(h - int(r.y));
                        }
                        const float k[4] = {float(below(16)), float(below(16)), float(below(16)), 0};
                        id<MTLRenderPipelineState> state = pipeline(which, attachments, blend);
                        if (!state) {
                            fprintf(stderr, "pipeline: %s\n", error.localizedDescription.UTF8String);
                            return 2;
                        }
                        [e setRenderPipelineState:state];
                        [e setScissorRect:r];
                        [e setFragmentBytes:k length:sizeof k atIndex:0];
                        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        for (int y = 0; y < kSide; y++) {
                            for (int x = 0; x < kSide; x++) {
                                if (px[x] < int(r.x) || px[x] >= int(r.x + r.width)) continue;
                                if (py[y] < int(r.y) || py[y] >= int(r.y + r.height)) continue;
                                Pixel &p = now[y * kSide + x];
                                const Pixel out = s.model(p, k);
                                for (int i = 0; i < 3; i++)
                                    if (s.mask >> i & 1) p[i] = float(_Float16(blend && i ? p[i] + out[i] : out[i]));
                            }
                        }
                        for (int i = 0; i < 3; i++) defined[i] |= s.mask >> i & 1;
                    }
                    [e endEncoding];
                    for (int i = 0; i < attachments; i++) {
                        if (transient[i]) continue;
                        written[i] = true;
                        for (size_t j = 0; j < kept.size(); j++) kept[j][i] = now[j][i];
                    }
                    if (!below(5)) {
                        [cb commit];
                        cb = [queue commandBuffer];
                    }
                }
                const NSUInteger pitch = (w * 8 + 255) & ~255;
                id<MTLBuffer> out[3];
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                for (int i = 0; i < 3; i++) {
                    out[i] = [device newBufferWithLength:pitch * h options:MTLResourceStorageModeShared];
                    if (written[i])
                        [b copyFromTexture:stored[i]
                                         sourceSlice:0
                                         sourceLevel:0
                                        sourceOrigin:MTLOriginMake(0, 0, 0)
                                          sourceSize:MTLSizeMake(w, h, 1)
                                            toBuffer:out[i]
                                   destinationOffset:0
                              destinationBytesPerRow:pitch
                            destinationBytesPerImage:pitch * h];
                }
                [b endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                int wrong = 0;
                for (int j = 0; j < kSide * kSide * 3; j++) {
                    const int i = j % 3, x = px[j / 3 % kSide], y = py[j / 3 / kSide];
                    if (!written[i]) continue;
                    points++;
                    auto *got = (const _Float16 *)((const char *)out[i].contents + y * pitch) + x * 4;
                    const float want = kept[j / 3][i];
                    bool same = true;
                    for (int c = 0; c < 4; c++) same &= float(got[c]) == want;
                    if (!same && !wrong++ && bad < 5)
                        printf("case %d %dx%d: color %d at %d,%d is %g, want %g\n", n, w, h, i, x, y, float(got[0]),
                               want);
                }
                bad += wrong || cb.error;
            }
        }
        printf("%s, seed %d: %d of %d cases wrong, %d memoryless attachments, %ld points\n", device.name.UTF8String,
               seed, bad, cases, transients, points);
        return bad != 0;
    }
}
