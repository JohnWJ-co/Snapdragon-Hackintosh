/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host test for X1EStreamSource's stop / start: a worker whose kernel read outlives stop's bounded wait must neither
 * send its late frame nor release the stream a newer start owns. The kext's sysctls are faked here.
 * clang -fobjc-arc -framework Foundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
 *   -framework Accelerate -Itools/stage5-camera tools/stage5-camera/cmio/test_stream_restart.m -o /tmp/t && /tmp/t
 */
#include <pthread.h>
#include <stddef.h>
static int fakeSysctl(const char *name, void *oldp, size_t *lenp, void *newp, size_t newlen);
#define sysctlbyname fakeSysctl
#define main extensionMain
#define X1E_CAMERA_DEVICE "00000000-0000-0000-0000-000000000001"
#define X1E_CAMERA_STREAM "00000000-0000-0000-0000-000000000002"
#include <sys/types.h>
#include "X1ECameraExtension.m"
#undef main

enum { W = 1928, H = 1092, STRIDE = 2416, FRAME = STRIDE * H };  /* the sensor's RAW10 mode */
static atomic_int gReleases, gSends, gLate, gSlowReads;
static atomic_uint gSeq;
static _Atomic(pthread_t) gOldWorker, gLastReader;

static int fakeSysctl(const char *name, void *oldp, size_t *lenp, void *newp, size_t newlen)
{
    (void)newp; (void)newlen;
    if (!strcmp(name, "debug.x1e_camera_release")) { atomic_fetch_add(&gReleases, 1); return 0; }
    if (strcmp(name, "debug.x1e_camera_next")) { errno = ENOENT; return -1; }
    static size_t need;
    need = sizeof(struct x1e_cam_live_header) + FRAME;
    if (!oldp) { *lenp = need; return 0; }
    atomic_store(&gLastReader, pthread_self());
    if (atomic_load(&gSlowReads) > 0) { atomic_fetch_sub(&gSlowReads, 1); usleep(1600000); }
    else usleep(20000);
    memset(oldp, 0x20, need);
    struct x1e_cam_live_header *h = oldp;
    memset(h, 0, sizeof(*h));
    h->magic = X1E_CAM_LIVE_MAGIC;
    h->header_bytes = sizeof(*h);
    h->frame_bytes = FRAME;
    h->seq = atomic_fetch_add(&gSeq, 1) + 1;
    h->width = W; h->height = H; h->stride = STRIDE; h->black_level = 64; h->bayer = X1E_CAM_BAYER_GRBG;
    h->mean16_r = h->mean16_g = h->mean16_b = 32 * 16;
    h->again_x16 = 16; h->dgain_x1024 = 1024; h->mode = 1;
    *lenp = need;
    return 0;
}

@interface FakeStream : NSObject
@end
@implementation FakeStream
- (void)sendSampleBuffer:(CMSampleBufferRef)sb discontinuity:(uint32_t)d hostTimeInNanoseconds:(uint64_t)ns
{
    (void)sb; (void)d; (void)ns;
    atomic_fetch_add(&gSends, 1);
    if (atomic_load(&gOldWorker) && pthread_equal(pthread_self(), atomic_load(&gOldWorker))) atomic_fetch_add(&gLate, 1);
}
@end

static int gFails;
#define CHECK(c) do { if (!(c)) { ++gFails; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

int main(void)
{
    @autoreleasepool {
        gLog = os_log_create("com.x1e.camera", "test");
        X1EStreamSource *s = [X1EStreamSource new];
        s.stream = (CMIOExtensionStream *)(id)[FakeStream new];

        /* ordinary start and stop: frames, one release, silence afterwards */
        CHECK([s startStreamAndReturnError:NULL]);
        usleep(700000);
        [s stopStreamAndReturnError:NULL];
        CHECK(atomic_load(&gSends) > 2 && atomic_load(&gReleases) == 1);
        const int sent = atomic_load(&gSends);
        usleep(200000);
        CHECK(atomic_load(&gSends) == sent);

        /* a read that outlives stop, then a new start: the old worker stays silent and leaves the stream alone */
        CHECK([s startStreamAndReturnError:NULL]);
        usleep(300000);
        atomic_store(&gSlowReads, 1);
        while (atomic_load(&gSlowReads)) usleep(1000);
        atomic_store(&gOldWorker, atomic_load(&gLastReader));
        [s stopStreamAndReturnError:NULL];
        const int before = atomic_load(&gReleases), n = atomic_load(&gSends);
        CHECK([s startStreamAndReturnError:NULL]);
        usleep(1500000);
        const int late = atomic_load(&gLate);
        CHECK(late == 0);
        atomic_store(&gOldWorker, (pthread_t)0);  /* that thread has ended: a later one may get the same pthread_t */
        CHECK(atomic_load(&gReleases) == before);
        CHECK(atomic_load(&gSends) > n + 5);
        [s stopStreamAndReturnError:NULL];
        CHECK(atomic_load(&gReleases) == before + 1);

        /* quick restarts */
        const int r0 = atomic_load(&gReleases);
        for (int i = 0; i < 20; ++i) {
            CHECK([s startStreamAndReturnError:NULL]);
            usleep((useconds_t)(i * 3000));
            [s stopStreamAndReturnError:NULL];
        }
        CHECK(atomic_load(&gReleases) == r0 + 20);
        printf("stream restart: %d frames, %d late, %s\n", atomic_load(&gSends), late, gFails ? "FAIL" : "PASS");
    }
    return gFails != 0;
}
