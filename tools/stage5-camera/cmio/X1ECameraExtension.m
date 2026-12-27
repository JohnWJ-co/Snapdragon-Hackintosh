/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECameraExtension: the CoreMediaIO camera extension (C5) that makes the X1E front camera a system camera for
 * FaceTime / Photo Booth / QuickTime / browsers / video-call clients.
 *
 *   frames   the X1ECamera kext's level 4 stream (X1ECameraABI.h) through its read-only sysctls: reading
 *            debug.x1e_camera_next starts the stream and returns the next RAW10 frame, reading debug.x1e_camera_release
 *            stops it. The system runs CMIO extensions under the "cmioextension" sandbox, which denies sysctl writes.
 *   ISP      x1e_isp.h (gray-world white balance, demosaic, colour matrix, sRGB) into a 1920x1080 BGRA scratch,
 *            then scale/crop and publish as BT.709 420v (preferred, video-call path) or BGRA (compatibility fallback).
 *   formats  420v BT.709 1280x720 (default), 1920x1080, 640x480; BGRA 1280x720, 1920x1080, 640x480; 15..30 fps.
 *   pools    IOSurface-backed, Metal-compatible, minimum 24 buffers, 24-buffer allocation threshold.
 *
 * Written for this project from Apple's CMIOExtension headers; no code from other camera extensions.
 */
#import <Accelerate/Accelerate.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <stdatomic.h>
#include <sys/sysctl.h>

#include "../../stage1-kc/native-camera/X1ECameraABI.h"
#include "X1ECameraFormats.h"

enum { SW = 1920, SH = 1080 };  /* ISP scratch: the sensor's centred 16:9 window */

static os_log_t gLog;

static void releaseStream(void)
{
    int v = 0;
    size_t len = sizeof(v);
    (void)sysctlbyname("debug.x1e_camera_release", &v, &len, NULL, 0);
}

static NSDictionary *timeDict(CMTime t) { return CFBridgingRelease(CMTimeCopyAsDictionary(t, kCFAllocatorDefault)); }

/* ------------------------------------------------------------------------------------------------------------ */

@interface X1EStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
@end

@implementation X1EStreamSource {
    NSArray<CMIOExtensionStreamFormat *> *_formats;
    CMFormatDescriptionRef _desc[X1E_CMIO_FORMAT_COUNT];
    CVPixelBufferPoolRef _pool[X1E_CMIO_FORMAT_COUNT];
    NSObject *_stateLock;
    NSObject *_ownerLock;   /* which worker owns the kernel stream: a start and a release never overlap */
    NSUInteger _active;
    CMTime _duration;
    NSThread *_worker;
    atomic_bool _running;
    atomic_bool _finished;
    _Atomic uint64_t _gen;  /* bumped per start: a worker left over from a quick stop/start exits quietly */
}

- (instancetype)init
{
    if (!(self = [super init])) return nil;
    _stateLock = [NSObject new];
    _ownerLock = [NSObject new];
    _active = 0;  /* 1280x720 420v BT.709 */
    _duration = CMTimeMake(1, X1E_CMIO_DEFAULT_FPS);
    atomic_init(&_running, false);
    atomic_init(&_finished, true);
    atomic_init(&_gen, 0);

    NSMutableArray<CMIOExtensionStreamFormat *> *formats = [NSMutableArray array];
    for (NSUInteger i = 0; i < X1E_CMIO_FORMAT_COUNT; ++i) {
        const X1ECameraFormatSpec *spec = &kX1ECameraFormats[i];
        if (!x1eCmioMakeFormatDescription(spec, &_desc[i]) || !x1eCmioMakePool(spec, &_pool[i])) {
            os_log_error(gLog, "failed to create format/pool %lu", (unsigned long)i);
            for (NSUInteger j = 0; j < i; ++j) {
                if (_desc[j]) CFRelease(_desc[j]);
                if (_pool[j]) CVPixelBufferPoolRelease(_pool[j]);
                _desc[j] = NULL;
                _pool[j] = NULL;
            }
            return nil;
        }
        [formats addObject:[CMIOExtensionStreamFormat streamFormatWithFormatDescription:_desc[i]
                                                                       maxFrameDuration:CMTimeMake(1, X1E_CMIO_MIN_FPS)
                                                                       minFrameDuration:CMTimeMake(1, X1E_CMIO_DEFAULT_FPS)
                                                            validFrameDurations:nil]];
    }
    _formats = formats;
    return self;
}

- (void)dealloc
{
    [self stopStreamAndReturnError:NULL];
    for (NSUInteger i = 0; i < X1E_CMIO_FORMAT_COUNT; ++i) {
        if (_desc[i]) CFRelease(_desc[i]);
        if (_pool[i]) CVPixelBufferPoolRelease(_pool[i]);
        _desc[i] = NULL;
        _pool[i] = NULL;
    }
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats { return _formats; }

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex, CMIOExtensionPropertyStreamFrameDuration,
                                 CMIOExtensionPropertyStreamMaxFrameDuration, nil];
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
    (void)outError;
    CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    NSUInteger active;
    CMTime duration;
    @synchronized(_stateLock) {
        active = _active;
        duration = _duration;
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex])
        p.activeFormatIndex = @(active);
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration])
        p.frameDuration = timeDict(duration);
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration])
        p.maxFrameDuration = timeDict(CMTimeMake(1, X1E_CMIO_MIN_FPS));
    return p;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)p error:(NSError **)outError
{
    NSUInteger nextActive = 0;
    CMTime nextDuration = kCMTimeInvalid;
    if (p.activeFormatIndex) {
        NSInteger idx = p.activeFormatIndex.integerValue;
        if (idx < 0 || (NSUInteger)idx >= X1E_CMIO_FORMAT_COUNT) {
            if (outError) *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
            return NO;
        }
        nextActive = (NSUInteger)idx;
    }
    if (p.frameDuration) {
        CMTime t = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)p.frameDuration);
        if (!CMTIME_IS_NUMERIC(t) || t.value <= 0 || t.timescale <= 0) {
            if (outError) *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
            return NO;
        }
        const CMTime minD = CMTimeMake(1, X1E_CMIO_DEFAULT_FPS);
        const CMTime maxD = CMTimeMake(1, X1E_CMIO_MIN_FPS);
        if (CMTimeCompare(t, minD) < 0) t = minD;
        if (CMTimeCompare(t, maxD) > 0) t = maxD;
        nextDuration = t;
    }
    @synchronized(_stateLock) {
        if (p.activeFormatIndex) _active = nextActive;
        if (p.frameDuration) _duration = nextDuration;
    }
    if (p.activeFormatIndex) {
        const X1ECameraFormatSpec *spec = &kX1ECameraFormats[nextActive];
        os_log(gLog, "active format %lu (%ux%u %s)", (unsigned long)nextActive, spec->width, spec->height,
               spec->is420v ? "420v" : "BGRA");
    }
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
    (void)client;
    return YES;
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
    size_t cap = 0;
    if (sysctlbyname("debug.x1e_camera_next", NULL, &cap, NULL, 0) != 0) {
        const int err = errno;
        os_log_error(gLog, "debug.x1e_camera_next unavailable: %{public}s", strerror(err));
        if (outError) *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:err userInfo:nil];
        return NO;
    }
    uint64_t gen;
    @synchronized(_ownerLock) {
        gen = atomic_fetch_add(&_gen, 1) + 1;
        atomic_store(&_finished, false);
        atomic_store(&_running, true);
    }
    _worker = [[NSThread alloc] initWithTarget:self selector:@selector(loop:) object:@(gen)];
    _worker.qualityOfService = NSQualityOfServiceUserInteractive;
    _worker.name = @"x1e-camera";
    [_worker start];
    NSUInteger active;
    @synchronized(_stateLock) { active = _active; }
    const X1ECameraFormatSpec *spec = &kX1ECameraFormats[active];
    os_log(gLog, "stream started (%ux%u %s)", spec->width, spec->height, spec->is420v ? "420v" : "BGRA");
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
    (void)outError;
    atomic_store(&_running, false);
    if (_worker) {
        /* Give the loop a bounded time to leave sysctl reads and exit before we drop its worker. */
        for (int i = 0; i < 500 && !atomic_load(&_finished); ++i) usleep(2000);
        _worker = nil;
    }
    os_log(gLog, "stream stop requested");
    return YES;
}

- (BOOL)owns:(uint64_t)gen { return atomic_load(&_running) && atomic_load(&_gen) == gen; }

/* a worker's last step: stop the sensor, unless a newer start already owns the stream */
- (void)finish:(uint64_t)gen
{
    @synchronized(_ownerLock) {
        if (atomic_load(&_gen) != gen) return;
        releaseStream();
        atomic_store(&_finished, true);
    }
}

- (void)loop:(NSNumber *)genObj
{
    const uint64_t gen = genObj.unsignedLongLongValue;
    size_t cap = 0;
    if (sysctlbyname("debug.x1e_camera_next", NULL, &cap, NULL, 0) != 0) {
        os_log_error(gLog, "debug.x1e_camera_next unavailable: %{public}s", strerror(errno));
        [self finish:gen];
        return;
    }
    uint8_t *buf = malloc(cap);
    uint8_t *scratch = malloc((size_t)SW * SH * 4u);
    uint8_t *acc = calloc((size_t)SW * SH, 4u);
    uint8_t *bgraTemp = malloc((size_t)SW * SH * 4u);
    struct x1e_isp *isp = calloc(1, sizeof(*isp));
    if (!buf || !scratch || !acc || !bgraTemp || !isp) {
        os_log_error(gLog, "buffer allocation failed");
        free(isp);
        free(bgraTemp);
        free(acc);
        free(scratch);
        free(buf);
        [self finish:gen];
        return;
    }
    x1e_isp_init(isp, 64);
    const struct x1e_cam_live_header *hd = (const struct x1e_cam_live_header *)buf;
    uint32_t seq = 0, prevSeq = 0, frames = 0, fails = 0, poolFails = 0;
    BOOL haveSeq = NO, hadDrop = NO, sentAny = NO;
    uint64_t lastPtsNs = 0;
    float boost = 1.0f;
    BOOL first = YES;
    BOOL shutterWasClosed = NO;
    uint64_t tick = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NSDictionary *poolAux = @{ (__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @(X1E_CMIO_POOL_BUFFERS) };
    /* A pool per frame: this thread has no run loop to drain what sending a frame autoreleases. */
    while ([self owns:gen]) @autoreleasepool {
        size_t len = cap;
        if (sysctlbyname("debug.x1e_camera_next", buf, &len, NULL, 0) != 0) {
            if (errno == EAGAIN) continue;
            /* the next read restarts a stream that ended (stall, error) */
            os_log(gLog, "frame read failed (%{public}s), retrying", strerror(errno));
            if (++fails > 20) break;
            usleep(300000);
            continue;
        }
        if (![self owns:gen]) break;  /* stopped, or restarted, while this read waited for a frame */
        fails = 0;
        if (hd->magic != X1E_CAM_LIVE_MAGIC || hd->header_bytes + hd->frame_bytes > len) break;
        seq = hd->seq;
        if (haveSeq && seq != prevSeq + 1u) hadDrop = YES;
        prevSeq = seq;
        haveSeq = YES;
        const BOOL closed = (hd->shutter & X1E_CAM_SHUTTER_CLOSED) != 0;
        if (closed != shutterWasClosed) {
            os_log(gLog, "camera shutter %{public}s", closed ? "closed: sending black" : "opened");
            shutterWasClosed = closed;
            first = YES;  /* white balance and smoothing start over when the picture comes back */
        }
        const uint8_t *raw = buf + hd->header_bytes;
        float mean[3] = { 0, 0, 0 };
        if (closed) {
            /* the kext already blanks the frame; skip the ISP and send plain black */
            for (size_t i = 0; i < (size_t)SW * SH; ++i) ((uint32_t *)acc)[i] = 0xFF000000u;
            goto publish;
        }
        x1e_isp_means(raw, hd->stride, hd->width, hd->height, hd->black_level, mean);
        if (hd->mode == 1) {
            x1e_isp_gray_world(isp, mean, first ? 1.0f : 0.1f);
            const float target = 0.18f * (1023.0f - (float)hd->black_level);
            float want = mean[1] > 0.5f ? target / mean[1] : 8.0f;
            want = want < 1.0f ? 1.0f : want > 6.0f ? 6.0f : want;
            if (!(hd->again_x16 >= 0xF8u && hd->ae_converged == 0u)) want = 1.0f;  /* digital boost only at max gain */
            boost += (want - boost) * 0.1f;
            isp->exposure = boost;
        } else {
            isp->wb[0] = isp->wb[1] = isp->wb[2] = 1.0f;
            isp->exposure = 1.0f;
        }
        /* not mirrored: CMIO clients (Photo Booth, FaceTime) mirror the preview themselves */
        x1e_isp_process(isp, raw, hd->stride, hd->width, hd->height, ((hd->width - SW) / 2u) & ~1u,
                        ((hd->height - SH) / 2u) & ~1u, SW, SH, scratch, SW * 4u, X1E_ISP_BGRA, 0);
        const uint32_t weight = boost > 1.5f ? (uint32_t)(256.0f / (1.0f + (boost - 1.0f) * 0.6f)) : 256u;
        x1e_isp_temporal(acc, scratch, (size_t)SW * SH * 4u, first ? 256u : weight < 64u ? 64u : weight);
        first = NO;
    publish:;
        NSUInteger fi;
        CMTime duration;
        @synchronized(_stateLock) {
            fi = _active;
            duration = _duration;
        }
        if (fi >= X1E_CMIO_FORMAT_COUNT) { hadDrop = YES; continue; }
        const X1ECameraFormatSpec *spec = &kX1ECameraFormats[fi];
        CVPixelBufferRef pb = NULL;
        CVReturn cvr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
            kCFAllocatorDefault, _pool[fi], (__bridge CFDictionaryRef)poolAux, &pb);
        if (cvr != kCVReturnSuccess || !pb) {
            if (pb) CVPixelBufferRelease(pb);
            hadDrop = YES;
            if ((++poolFails % 150u) == 1u)
                os_log_error(gLog, "pixel buffer pool exhausted/failed (cv=%d, format %lu)", cvr, (unsigned long)fi);
            continue;
        }
        x1eCmioAttachColorSpace(pb, spec);
        if (!x1eCmioRenderInto(acc, bgraTemp, pb, spec)) {
            CVPixelBufferRelease(pb);
            hadDrop = YES;
            continue;
        }
        const uint64_t hostNsRaw = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t hostNs = hostNsRaw > lastPtsNs ? hostNsRaw : lastPtsNs + 1000ull;
        lastPtsNs = hostNs;
        CMSampleTimingInfo timing = { duration, CMTimeMake((int64_t)hostNs, 1000000000), kCMTimeInvalid };
        CMIOExtensionStreamDiscontinuityFlags disc = CMIOExtensionStreamDiscontinuityFlagNone;
        if (!sentAny) disc |= CMIOExtensionStreamDiscontinuityFlagTime;
        if (hadDrop) {
            disc |= CMIOExtensionStreamDiscontinuityFlagSampleDropped;
            hadDrop = NO;
        }
        CMSampleBufferRef sb = NULL;
        const OSStatus st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL,
                                                               _desc[fi], &timing, &sb);
        CVPixelBufferRelease(pb);
        if (![self owns:gen]) {  /* stopped during the ISP: the client expects no more frames */
            if (sb) CFRelease(sb);
            break;
        }
        if (st == noErr && sb) {
            [self.stream sendSampleBuffer:sb
                            discontinuity:disc
                    hostTimeInNanoseconds:hostNs];
            CFRelease(sb);
            sentAny = YES;
            ++frames;
        } else {
            hadDrop = YES;
        }
        if (hostNs - tick >= 5000000000ull) {
            os_log(gLog, "%u frames in 5 s, kernel fps %u.%02u, gain x%u/16, boost %.1f, format %lu (%s)", frames,
                   hd->fps_x100 / 100u, hd->fps_x100 % 100u, hd->again_x16, (double)boost, (unsigned long)fi,
                   spec->is420v ? "420v" : "BGRA");
            frames = 0;
            tick = hostNs;
        }
    }
    [self finish:gen];
    free(isp);
    free(bgraTemp);
    free(acc);
    free(scratch);
    free(buf);
    os_log(gLog, "stream stopped");
}
@end

/* ------------------------------------------------------------------------------------------------------------ */

@interface X1EDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) X1EStreamSource *streamSource;
@end

@implementation X1EDeviceSource
- (instancetype)init
{
    if (!(self = [super init])) return nil;
    NSUUID *devID = [[NSUUID alloc] initWithUUIDString:@X1E_CAMERA_DEVICE];
    NSUUID *strID = [[NSUUID alloc] initWithUUIDString:@X1E_CAMERA_STREAM];
    _device = [CMIOExtensionDevice deviceWithLocalizedName:@"X1E FaceTime HD Camera"
                                                  deviceID:devID
                                            legacyDeviceID:@"x1e-ov02c10-front"
                                                    source:self];
    _streamSource = [X1EStreamSource new];
    _streamSource.stream = [CMIOExtensionStream streamWithLocalizedName:@"X1E FaceTime HD Camera"
                                                               streamID:strID
                                                              direction:CMIOExtensionStreamDirectionSource
                                                              clockType:CMIOExtensionStreamClockTypeHostTime
                                                                 source:_streamSource];
    NSError *e = nil;
    if (![_device addStream:_streamSource.stream error:&e]) os_log_error(gLog, "addStream: %{public}@", e);
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType, CMIOExtensionPropertyDeviceModel, nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
    (void)outError;
    CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    /* not 'bltn': WindowServer draws the camera-in-use indicator for built-in cameras with the Apple Silicon secure
     * indicator (SIL, assets in the ExclaveOS cryptex), which this machine lacks; it threw in CASecureIndicatorLayer and
     * WindowServer aborted (measured, 27.3). As a USB camera the ordinary indicator is drawn. */
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) p.transportType = @((uint32_t)'usb ');
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = @"OV02C10 (Yoga Slim 7x)";
    return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)p error:(NSError **)outError
{
    (void)p;
    (void)outError;
    return YES;
}
@end

/* ------------------------------------------------------------------------------------------------------------ */

@interface X1EProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) X1EDeviceSource *deviceSource;
@end

@implementation X1EProviderSource
- (instancetype)initWithQueue:(dispatch_queue_t)q
{
    if (!(self = [super init])) return nil;
    _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:q];
    _deviceSource = [X1EDeviceSource new];
    NSError *e = nil;
    if (![_provider addDevice:_deviceSource.device error:&e]) os_log_error(gLog, "addDevice: %{public}@", e);
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError
{
    (void)outError;
    os_log(gLog, "client %{public}@ (pid %d) connected", client.clientID, client.pid);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
    os_log(gLog, "client %{public}@ gone", client.clientID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:CMIOExtensionPropertyProviderManufacturer, CMIOExtensionPropertyProviderName, nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                               error:(NSError **)outError
{
    (void)outError;
    CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) p.manufacturer = @"X1E Hackintosh";
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) p.name = @"X1E Camera";
    return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)p error:(NSError **)outError
{
    (void)p;
    (void)outError;
    return YES;
}
@end

int main(void)
{
    @autoreleasepool {
        gLog = os_log_create("com.x1e.camera", "extension");
        os_log(gLog, "X1E camera extension starting (pid %d)", getpid());
        /* what the cmioextension sandbox lets through (reads; writes are denied, measured) */
        static const char *const names[] = { "debug.x1e_camera_status", "debug.x1e_camera_next", "debug.x1e_camera_release" };
        for (unsigned i = 0; i < 3; ++i) {
            size_t len = 0;
            const int r = sysctlbyname(names[i], NULL, &len, NULL, 0);
            os_log(gLog, "sandbox probe: read %{public}s -> %d (%{public}s) len %zu", names[i], r, r ? strerror(errno) : "ok", len);
        }
        X1EProviderSource *src = [[X1EProviderSource alloc] initWithQueue:nil];
        [CMIOExtensionProvider startServiceWithProvider:src.provider];
        CFRunLoopRun();
    }
    return 0;
}
