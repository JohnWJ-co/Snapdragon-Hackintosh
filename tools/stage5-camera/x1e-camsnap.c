/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e-camsnap: drives the X1ECamera kext's level 4 stream from user space (macOS, no privileges needed).
 *
 *   x1e-camsnap [-b] [-s seconds] [-o out.ppm] [-r out.raw] [-p] [-m] [-k]
 *     -b  colour bars instead of the real image      -s  stream this long (default 4 s)
 *     -o  the last frame through the software ISP (1920x1080 binary PPM)
 *     -r  the last frame as it came (MIPI RAW10, 1928x1092, stride 2416)
 *     -p  run the ISP on every frame (measures its cost)   -m  mirror   -k  leave the stream running
 * Prints one line per second: frames read, sensor fps, exposure, gains, channel means, AE state.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "../stage1-kc/native-camera/X1ECameraABI.h"
#include "x1e_isp.h"

enum { OW = 1920, OH = 1080 };

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int set_stream(int mode)
{
    if (sysctlbyname("debug.x1e_camera_stream", NULL, NULL, &mode, sizeof(mode)) != 0) {
        fprintf(stderr, "debug.x1e_camera_stream=%d: %s\n", mode, strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int bars = 0, keep = 0, every = 0, mirror = 0, opt;
    double seconds = 4.0;
    const char *ppm = NULL, *rawOut = NULL;
    while ((opt = getopt(argc, argv, "bs:o:r:pmk")) != -1) {
        switch (opt) {
        case 'b': bars = 1; break;
        case 's': seconds = atof(optarg); break;
        case 'o': ppm = optarg; break;
        case 'r': rawOut = optarg; break;
        case 'p': every = 1; break;
        case 'm': mirror = 1; break;
        case 'k': keep = 1; break;
        default: fprintf(stderr, "usage: %s [-b] [-s sec] [-o out.ppm] [-r out.raw] [-p] [-m] [-k]\n", argv[0]); return 2;
        }
    }
    size_t cap = 0;
    if (sysctlbyname("debug.x1e_camera_live", NULL, &cap, NULL, 0) != 0 || cap < sizeof(struct x1e_cam_live_header)) {
        fprintf(stderr, "debug.x1e_camera_live: %s\n", strerror(errno));
        return 1;
    }
    uint8_t *buf = malloc(cap);
    uint8_t *rgb = malloc((size_t)OW * OH * 3u);
    static struct x1e_isp isp;
    x1e_isp_init(&isp, 64);
    if (!buf || !rgb) return 1;
    if (set_stream(bars ? 2 : 1) != 0) return 1;
    const double t0 = now_s();
    double tick = t0, ispMs = 0;
    uint32_t seq = 0, got = 0, gotTick = 0, again = 0, ispRuns = 0;
    const struct x1e_cam_live_header *h = (const struct x1e_cam_live_header *)buf;
    int rc = 0;
    while (now_s() - t0 < seconds) {
        size_t len = cap;
        if (sysctlbyname("debug.x1e_camera_live", buf, &len, &seq, sizeof(seq)) != 0) {
            if (errno == EAGAIN) { ++again; continue; }
            fprintf(stderr, "live read: %s (after %u frames)\n", strerror(errno), got);
            rc = 1;
            break;
        }
        if (h->magic != X1E_CAM_LIVE_MAGIC || len != h->header_bytes + h->frame_bytes) {
            fprintf(stderr, "bad live header (len %zu)\n", len);
            rc = 1;
            break;
        }
        if (seq && h->seq != seq + 1u) fprintf(stderr, "  skipped %u frame(s) at seq %u\n", h->seq - seq - 1u, h->seq);
        seq = h->seq;
        ++got;
        const uint8_t *raw = buf + h->header_bytes;
        if (every) {
            const double a = now_s();
            float mean[3];
            x1e_isp_means(raw, h->stride, h->width, h->height, h->black_level, mean);
            if (!bars) x1e_isp_white_balance(&isp, raw, h->stride, h->width, h->height, 0.2f);
            x1e_isp_process(&isp, raw, h->stride, h->width, h->height, (h->width - OW) / 2, (h->height - OH) / 2, OW, OH, rgb,
                            OW * 3, X1E_ISP_RGB, mirror);
            ispMs += (now_s() - a) * 1e3;
            ++ispRuns;
        }
        const double t = now_s();
        if (t - tick >= 1.0) {
            printf("t=%.1fs read=%.1f/s seq=%u sensor=%u.%02ufps exp=%u/%u ag=%.2fx dg=%.2fx rgb=%.1f/%.1f/%.1f clip=%u%% ae=%s "
                   "late=%u eagain=%u%s\n",
                   t - t0, (got - gotTick) / (t - tick), h->seq, h->fps_x100 / 100u, h->fps_x100 % 100u, h->exposure_lines,
                   h->vts, h->again_x16 / 16.0, h->dgain_x1024 / 1024.0, h->mean16_r / 16.0, h->mean16_g / 16.0,
                   h->mean16_b / 16.0, h->clip_permille / 10u, h->ae_converged ? "ok" : "..", h->late_frames, again,
                   every ? "" : "");
            if (every && ispRuns) printf("  isp %.1f ms/frame, wb r=%.2f b=%.2f\n", ispMs / ispRuns, isp.wb[0], isp.wb[2]);
            fflush(stdout);
            tick = t;
            gotTick = got;
        }
    }
    if (got && rawOut) {
        FILE *f = fopen(rawOut, "wb");
        if (f) { fwrite(buf + h->header_bytes, 1, h->frame_bytes, f); fclose(f); }
    }
    if (got && ppm) {
        const uint8_t *raw = buf + h->header_bytes;
        float mean[3];
        x1e_isp_means(raw, h->stride, h->width, h->height, h->black_level, mean);
        if (!bars) x1e_isp_white_balance(&isp, raw, h->stride, h->width, h->height, 1.0f);
        x1e_isp_process(&isp, raw, h->stride, h->width, h->height, (h->width - OW) / 2, (h->height - OH) / 2, OW, OH, rgb,
                        OW * 3, X1E_ISP_RGB, mirror);
        FILE *f = fopen(ppm, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", OW, OH);
            fwrite(rgb, 1, (size_t)OW * OH * 3u, f);
            fclose(f);
        }
        printf("saved %s: means %.1f/%.1f/%.1f wb r=%.2f b=%.2f\n", ppm, mean[0], mean[1], mean[2], isp.wb[0], isp.wb[2]);
    }
    printf("frames read %u in %.1f s, last seq %u\n", got, now_s() - t0, seq);
    if (!keep) set_stream(0);
    int state = 0;
    size_t sl = sizeof(state);
    if (sysctlbyname("debug.x1e_camera_stream", &state, &sl, NULL, 0) == 0) printf("stream state %d\n", state);
    return rc;
}
