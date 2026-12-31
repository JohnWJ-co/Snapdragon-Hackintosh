// SPDX-License-Identifier: MIT
// Creating a texture must not wait for the frame that the GPU is drawing.
//
//   clang++ -fobjc-arc -O2 -std=c++17 texture_while_busy.mm -framework Metal -framework Foundation -o texture_while_busy
//   ./texture_while_busy                    measures; returns 0 if the median stays below 1 ms
//   ./texture_while_busy kill [seconds]     kills clients that have work in flight and checks the pixels of another one
//
// One thread keeps the GPU busy with frames of a few ms, so a completion thread always sleeps in the driver until a
// frame is done. The main thread creates small textures and, now and then, a large one that pushes the small ones out
// of the pool of the Metal bundle: nearly every texture then needs new memory, which has to be mapped.
// "kill" can hang a driver that frees memory the GPU still uses. Save your work first.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <atomic>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>
extern char **environ;

static uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static id<MTLRenderPipelineState> makePipeline(id<MTLDevice> d, MTLPixelFormat format, int steps) {
    NSString *src = [NSString stringWithFormat:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 v(uint i [[vertex_id]]) { float2 q = float2((i << 1) & 2, i & 2); return float4(q * 2 - 1, 0, 1); }\n"
        "fragment float4 f(float4 p [[position]], constant float4 &c [[buffer(0)]]) {\n"
        "  float a = p.x; for (int i = 0; i < %d; i++) a = sin(a) + cos(p.y + a); return c + a * 1e-9; }", steps];
    NSError *error = nil;
    id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&error];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"v"];
    pd.fragmentFunction = [lib newFunctionWithName:@"f"];
    pd.colorAttachments[0].pixelFormat = format;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!ps) {
        fprintf(stderr, "pipeline: %s\n", error.localizedDescription.UTF8String);
        exit(2);
    }
    return ps;
}

static id<MTLTexture> makeTexture(id<MTLDevice> d, MTLPixelFormat format, NSUInteger w, NSUInteger h) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    t.storageMode = MTLStorageModePrivate;
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return [d newTextureWithDescriptor:t];
}

static void drawInto(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> ps, float red) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    const float color[4] = {red, 0, 1, 1};
    [e setRenderPipelineState:ps];
    [e setFragmentBytes:color length:sizeof(color) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

static int measure() {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    id<MTLRenderPipelineState> ps = makePipeline(d, MTLPixelFormatRGBA16Float, 60);
    std::atomic<bool> stop{false};
    std::thread gpu([&] {
        id<MTLCommandQueue> q = [d newCommandQueue];
        id<MTLTexture> target = makeTexture(d, MTLPixelFormatRGBA16Float, 2944, 1840);
        dispatch_semaphore_t slots = dispatch_semaphore_create(2);
        while (!stop) @autoreleasepool {
            dispatch_semaphore_wait(slots, DISPATCH_TIME_FOREVER);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            drawInto(cb, target, ps, 0);
            [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(slots); }];
            [cb commit];
        }
        for (int i = 0; i < 2; i++) dispatch_semaphore_wait(slots, DISPATCH_TIME_FOREVER);
        for (int i = 0; i < 2; i++) dispatch_semaphore_signal(slots);
    });
    std::vector<uint64_t> us;
    NSMutableArray *live = [NSMutableArray array];
    const uint64_t start = nowNs();
    for (int i = 0; nowNs() - start < 4000000000ULL;) @autoreleasepool {
        const uint64_t t0 = nowNs();
        id<MTLTexture> t = makeTexture(d, MTLPixelFormatRGBA16Float, 64 + (i * 64) % 512, 192 + (i * 32) % 960);
        us.push_back((nowNs() - t0) / 1000);
        [live addObject:t];
        if (live.count > 40) [live removeObjectAtIndex:0];
        if (++i % 8 == 0) (void)makeTexture(d, MTLPixelFormatRGBA16Float, 1500 + i % 700, 1100);
        usleep(1500);
    }
    stop = true;
    gpu.join();
    std::sort(us.begin(), us.end());
    const size_t n = us.size();
    printf("%zu textures while the GPU is busy: median %llu us, p90 %llu us, max %llu us\n", n, us[n / 2], us[n * 9 / 10], us[n - 1]);
    return us[n / 2] < 1000 ? 0 : 1;
}

struct Result { std::atomic<int> checked{0}, wrong{0}; };

// Creates, draws, copies and drops textures of random sizes. With check == false most of them are dropped in flight.
static void churn(id<MTLDevice> d, id<MTLRenderPipelineState> ps, unsigned seed, double seconds, bool check, Result &r) {
    id<MTLCommandQueue> q = [d newCommandQueue];
    const uint64_t end = nowNs() + (uint64_t)(seconds * 1e9);
    while (nowNs() < end) @autoreleasepool {
        seed = seed * 1103515245 + 12345;
        const NSUInteger w = 64 + (seed >> 8) % 1500, h = 64 + (seed >> 16) % 900;
        const int red = 1 + (seed >> 5) % 254;
        id<MTLTexture> t = makeTexture(d, MTLPixelFormatRGBA8Unorm, w, h);
        id<MTLBuffer> b = [d newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        drawInto(cb, t, ps, red / 255.0f);
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                     toBuffer:b destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
        [blit endEncoding];
        [cb commit];
        if (!check && (seed & 3)) continue;
        [cb waitUntilCompleted];
        bool ok = cb.error == nil;
        const uint8_t *p = (const uint8_t *)b.contents;
        for (NSUInteger i = 0; ok && i < w * h; i += 997) ok = abs(p[i * 4] - red) <= 1 && p[i * 4 + 2] == 255;
        r.checked++;
        if (!ok) r.wrong++;
    }
}

static int child(int steps) {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    id<MTLRenderPipelineState> ps = makePipeline(d, MTLPixelFormatRGBA8Unorm, steps);
    static Result r;
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 3; i++) threads.emplace_back([=] { churn(d, ps, i * 7919 + 1, 5, false, r); });
    for (auto &t : threads) t.join();
    return 0;
}

static int killClients(const char *self, double seconds) {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    id<MTLRenderPipelineState> ps = makePipeline(d, MTLPixelFormatRGBA8Unorm, 10);
    Result r;
    std::thread checker([&] { churn(d, ps, 71262, seconds, true, r); });
    int killed = 0;
    const uint64_t end = nowNs() + (uint64_t)((seconds - 1) * 1e9);
    while (nowNs() < end) {
        pid_t pids[2];
        for (int i = 0; i < 2; i++) {
            char *args[] = {(char *)self, (char *)"child", (char *)(i ? "200" : "20"), nullptr};
            if (posix_spawn(&pids[i], self, nullptr, nullptr, args, environ) != 0) return 2;
        }
        usleep(350000 + arc4random_uniform(250000));
        for (pid_t p : pids) {
            kill(p, SIGKILL);
            waitpid(p, nullptr, 0);
            killed++;
        }
    }
    checker.join();
    printf("%d clients killed with work in flight: %d of %d pictures wrong\n", killed, (int)r.wrong, (int)r.checked);
    return r.wrong || !r.checked;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 2 && !strcmp(argv[1], "child")) return child(atoi(argv[2]));
        if (argc > 1 && !strcmp(argv[1], "kill")) return killClients(argv[0], argc > 2 ? atof(argv[2]) : 10);
        return measure();
    }
}
