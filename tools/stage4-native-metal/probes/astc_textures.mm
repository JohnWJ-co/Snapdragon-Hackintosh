// SPDX-License-Identifier: MIT
// xcrun clang++ -std=c++17 -O2 -fobjc-arc astc_textures.mm -framework Metal -framework Foundation -o astc_textures
// ./astc_textures write ref.bin     on a Mac with an Apple GPU
// ./astc_textures check ref.bin     on the machine under test
//
// Decodes the same ASTC blocks on both machines: all 14 block sizes in LDR and sRGB, 7 levels, 2 slices, and four ways to
// fill the texture. Every texel is read once and sampled once with a linear filter, and every level is copied back.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static NSString *const kSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct Args { uint w, h, level, slice, first; };
kernel void decode(texture2d_array<float> t [[texture(0)]], device uint2 *out [[buffer(0)]],
                   constant Args &a [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {
    constexpr sampler s(coord::normalized, filter::linear, mip_filter::nearest, address::clamp_to_edge);
    const float2 uv = (float2(p) + 0.8) / float2(a.w, a.h);
    out[a.first + p.y * a.w + p.x] = uint2(pack_float_to_unorm4x8(t.read(p, a.slice, a.level)),
                                           pack_float_to_unorm4x8(t.sample(s, uv, a.slice, level(a.level))));
})";
struct Args { uint32_t w, h, level, slice, first; };

struct Block { uint64_t lo, hi; };
struct Format { MTLPixelFormat sRGB, LDR; unsigned w, h; };
#define ASTC(W, H) {MTLPixelFormatASTC_##W##x##H##_sRGB, MTLPixelFormatASTC_##W##x##H##_LDR, W, H}
static const Format kFormats[] = {ASTC(4, 4),  ASTC(5, 4),  ASTC(5, 5),  ASTC(6, 5),   ASTC(6, 6),   ASTC(8, 5),  ASTC(8, 6),
                                  ASTC(8, 8),  ASTC(10, 5), ASTC(10, 6), ASTC(10, 8),  ASTC(10, 10), ASTC(12, 10), ASTC(12, 12)};

enum Fill { ReplaceRegion, BufferCopy, Heap, TextureCopy, FillCount };
static const char *const kFillName[] = {"replaceRegion", "buffer copy", "heap", "texture copy"};
static const unsigned kWidth = 101, kHeight = 67, kLevels = 7, kSlices = 2;
static const uint32_t kErrorColour = 0xFFFF00FF;
static const int kTolerance = 2;  // of 255; the two GPUs round differently

struct Region { unsigned level, slice, w, h, across = 0, down = 0; size_t offset = 0; uint32_t first = 0; };

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> decode;

static uint64_t seed;
static uint64_t next() {
    uint64_t z = (seed += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static MTLTextureDescriptor *describe(MTLPixelFormat format, unsigned w, unsigned h, unsigned slices, unsigned levels) {
    auto *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    d.textureType = MTLTextureType2DArray;
    d.arrayLength = slices;
    d.mipmapLevelCount = levels;
    d.usage = MTLTextureUsageShaderRead;
    return d;
}

static void dispatch(id<MTLComputeCommandEncoder> c, id<MTLTexture> t, id<MTLBuffer> out, Args a) {
    [c setComputePipelineState:decode];
    [c setTexture:t atIndex:0];
    [c setBuffer:out offset:0 atIndex:0];
    [c setBytes:&a length:sizeof a atIndex:1];
    [c dispatchThreads:MTLSizeMake(a.w, a.h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

// Most random blocks are not valid ASTC, and GPUs may disagree on the texels of an invalid block. Keep the ones that the
// reference GPU decodes without its error colour.
static std::vector<Block> validBlocks(MTLPixelFormat format, unsigned bw, unsigned bh) {
    const unsigned side = 96, w = side * bw, h = side * bh;
    std::vector<Block> random(side * side), valid;
    for (Block &b : random) b = {next(), next()};
    auto *d = describe(format, w, h, 1, 1);
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 slice:0 withBytes:random.data()
         bytesPerRow:side * sizeof(Block) bytesPerImage:random.size() * sizeof(Block)];
    id<MTLBuffer> out = [device newBufferWithLength:size_t(w) * h * 8 options:0];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    dispatch(c, t, out, {w, h, 0, 0, 0});
    [c endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    auto *texel = static_cast<const uint32_t *>(out.contents);
    for (unsigned n = 0; n < random.size(); n++) {
        bool ok = true;
        for (unsigned y = 0; y < bh; y++)
            for (unsigned x = 0; x < bw; x++)
                ok &= texel[2 * ((n / side * bh + y) * w + n % side * bw + x)] != kErrorColour;
        if (ok) valid.push_back(random[n]);
    }
    return valid;
}

static int channelDifference(uint32_t a, uint32_t b) {
    int worst = 0;
    for (int shift = 0; shift < 32; shift += 8) worst = std::max(worst, std::abs(int(a >> shift & 255) - int(b >> shift & 255)));
    return worst;
}

static bool run(MTLPixelFormat format, unsigned bw, unsigned bh, Fill fill, const std::vector<Region> &regions,
                const std::vector<Block> &blocks, std::vector<uint32_t> &want, bool record) {
    auto *d = describe(format, kWidth, kHeight, kSlices, kLevels);
    d.storageMode = fill == ReplaceRegion ? MTLStorageModeShared : MTLStorageModePrivate;
    id<MTLHeap> heap = nil;
    id<MTLTexture> t = nil, upload = nil;
    if (fill == Heap) {
        const MTLSizeAndAlign need = [device heapTextureSizeAndAlignWithDescriptor:d];
        auto *hd = [MTLHeapDescriptor new];
        hd.size = need.size * 2 + need.align;
        hd.storageMode = MTLStorageModePrivate;
        hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
        heap = need.size ? [device newHeapWithDescriptor:hd] : nil;
        id<MTLTexture> before = [heap newTextureWithDescriptor:d];  // so that the tested one does not start at 0
        t = before ? [heap newTextureWithDescriptor:d] : nil;
    } else {
        t = [device newTextureWithDescriptor:d];
    }
    upload = fill == TextureCopy ? [device newTextureWithDescriptor:d] : t;
    if (!t || !upload) {
        printf("%3lu %2ux%-2u %-13s FAIL refused\n", (unsigned long)format, bw, bh, kFillName[fill]);
        return false;
    }

    const size_t bytes = blocks.size() * sizeof(Block);
    id<MTLBuffer> in = [device newBufferWithBytes:blocks.data() length:bytes options:0];
    id<MTLBuffer> back = [device newBufferWithLength:bytes options:0];
    id<MTLBuffer> out = [device newBufferWithLength:want.size() * sizeof(uint32_t) options:0];
    const MTLOrigin zero = MTLOriginMake(0, 0, 0);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (fill == ReplaceRegion) {
        for (const Region &r : regions)
            [t replaceRegion:MTLRegionMake2D(0, 0, r.w, r.h) mipmapLevel:r.level slice:r.slice
                   withBytes:reinterpret_cast<const uint8_t *>(blocks.data()) + r.offset
                 bytesPerRow:r.across * sizeof(Block) bytesPerImage:r.across * r.down * sizeof(Block)];
    } else {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        for (const Region &r : regions)
            [b copyFromBuffer:in sourceOffset:r.offset sourceBytesPerRow:r.across * sizeof(Block)
                 sourceBytesPerImage:r.across * r.down * sizeof(Block) sourceSize:MTLSizeMake(r.w, r.h, 1)
                       toTexture:upload destinationSlice:r.slice destinationLevel:r.level destinationOrigin:zero];
        if (fill == TextureCopy)
            for (const Region &r : regions)
                [b copyFromTexture:upload sourceSlice:r.slice sourceLevel:r.level sourceOrigin:zero
                        sourceSize:MTLSizeMake(r.w, r.h, 1) toTexture:t destinationSlice:r.slice destinationLevel:r.level
                 destinationOrigin:zero];
        [b endEncoding];
    }
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    for (const Region &r : regions) dispatch(c, t, out, {r.w, r.h, r.level, r.slice, r.first});
    [c endEncoding];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    for (const Region &r : regions)
        [b copyFromTexture:t sourceSlice:r.slice sourceLevel:r.level sourceOrigin:zero sourceSize:MTLSizeMake(r.w, r.h, 1)
                       toBuffer:back destinationOffset:r.offset destinationBytesPerRow:r.across * sizeof(Block)
         destinationBytesPerImage:r.across * r.down * sizeof(Block)];
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    auto *got = static_cast<const uint32_t *>(out.contents);
    if (record) memcpy(want.data(), got, out.length);
    size_t wrong[2] = {};
    int worst[2] = {};
    for (size_t n = 0; n < want.size(); n++) {
        const int difference = channelDifference(got[n], want[n]);
        worst[n & 1] = std::max(worst[n & 1], difference);
        wrong[n & 1] += difference > kTolerance;
    }
    const bool copied = !memcmp(back.contents, blocks.data(), bytes);
    const bool ok = cb.status == MTLCommandBufferStatusCompleted && !wrong[0] && !wrong[1] && copied;
    if (!ok || fill == ReplaceRegion)
        printf("%3lu %2ux%-2u %-13s %s read: %zu wrong, worst %d/255; linear: %zu wrong, worst %d/255; copied back %s\n",
               (unsigned long)format, bw, bh, kFillName[fill], ok ? "ok  " : "FAIL", wrong[0], worst[0], wrong[1], worst[1],
               copied ? "intact" : "CHANGED");
    return ok;
}

int main(int argc, char **argv) { @autoreleasepool {
    const bool write = argc == 3 && !strcmp(argv[1], "write");
    if (!write && (argc != 3 || strcmp(argv[1], "check"))) {
        fprintf(stderr, "usage: %s write|check ref.bin\n", argv[0]);
        return 2;
    }
    FILE *ref = fopen(argv[2], write ? "wb" : "rb");
    if (!ref) { perror(argv[2]); return 2; }
    device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
    decode = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"decode"] error:&error];
    if (!decode) { printf("no pipeline: %s\n", error.localizedDescription.UTF8String); return 2; }

    int total = 0, good = 0;
    for (const Format &f : kFormats) for (const bool sRGB : {true, false}) {
        const MTLPixelFormat format = sRGB ? f.sRGB : f.LDR;
        seed = format;
        std::vector<Block> valid;
        uint32_t count = 0;
        if (write) {
            valid = validBlocks(format, f.w, f.h);
            count = uint32_t(valid.size());
            fwrite(&count, sizeof count, 1, ref);
            fwrite(valid.data(), sizeof(Block), count, ref);
        } else {
            if (fread(&count, sizeof count, 1, ref) != 1 || count > 1u << 16) { puts("bad reference file"); return 2; }
            valid.resize(count);
            if (fread(valid.data(), sizeof(Block), count, ref) != count) { puts("bad reference file"); return 2; }
        }
        if (valid.empty()) { puts("no valid blocks"); return 2; }

        std::vector<Region> regions;
        std::vector<Block> blocks;
        uint32_t texels = 0;
        seed = format + 1000;
        for (unsigned level = 0; level < kLevels; level++) for (unsigned slice = 0; slice < kSlices; slice++) {
            Region r = {level, slice, std::max(1u, kWidth >> level), std::max(1u, kHeight >> level)};
            r.across = (r.w + f.w - 1) / f.w;
            r.down = (r.h + f.h - 1) / f.h;
            r.offset = blocks.size() * sizeof(Block);
            r.first = texels;
            texels += r.w * r.h;
            for (unsigned n = 0; n < r.across * r.down; n++) {
                // One block in 16 is a constant colour (a void extent), which random bits almost never give.
                const bool constant = next() % 16 == 0;
                blocks.push_back(constant ? Block{0xFFFFFFFFFFFFFDFCull, next()} : valid[next() % valid.size()]);
            }
            regions.push_back(r);
        }

        std::vector<uint32_t> want(size_t(texels) * 2);
        if (!write && fread(want.data(), sizeof(uint32_t), want.size(), ref) != want.size()) { puts("bad reference file"); return 2; }
        for (int fill = 0; fill < FillCount; fill++) @autoreleasepool {
            const bool record = write && fill == ReplaceRegion;
            total++;
            good += run(format, f.w, f.h, Fill(fill), regions, blocks, want, record);
            if (record) fwrite(want.data(), sizeof(uint32_t), want.size(), ref);
        }
    }
    if (fclose(ref)) { perror(argv[2]); return 2; }
    printf("%s %d of %d\n", good == total ? "PASS" : "FAIL", good, total);
    return good != total;
}}
