/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Real-frame probe for the X1E camera -> ISP -> 420v/BGRA path used by the CMIO extension.
 * Uses the same read-only debug.x1e_camera_next / debug.x1e_camera_release sysctls as the extension,
 * so it needs no TCC/GUI. Prints per-format ranges, white-pixel counts and ISP/conversion timing.
 *
 * Build on macOS (or cross-compile arm64, macOS 15+):
 *   clang -O2 -Itools/stage5-camera -Itools/stage1-kc/native-camera \
 *     tools/stage5-camera/cmio/camera_420v_probe.c -lm -o /tmp/camera_420v_probe
 * Usage: camera_420v_probe [frames=30]
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "X1ECameraABI.h"
#include "x1e_isp.h"

enum { SW = 1920, SH = 1080 };

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    const int maxFrames = argc > 1 ? atoi(argv[1]) : 30;
    size_t cap = 0;
    if (sysctlbyname("debug.x1e_camera_next", NULL, &cap, NULL, 0) != 0 || cap < sizeof(struct x1e_cam_live_header)) {
        fprintf(stderr, "debug.x1e_camera_next: %s\n", strerror(errno));
        return 1;
    }
    uint8_t *buf = malloc(cap);
    uint8_t *scratch = malloc((size_t)SW * SH * 4u);
    uint8_t *acc = calloc((size_t)SW * SH, 4u);
    uint8_t *yPlane = malloc((size_t)SW * SH);
    uint8_t *uvPlane = malloc((size_t)SW * (SH / 2u));
    struct x1e_isp *isp = calloc(1, sizeof(*isp));
    if (!buf || !scratch || !acc || !yPlane || !uvPlane || !isp) return 2;
    x1e_isp_init(isp, 64);
    const struct x1e_cam_live_header *hd = (const struct x1e_cam_live_header *)buf;

    double ispTotal = 0, convTotal = 0;
    int frames = 0, eagain = 0, bad = 0;
    int yMin = 255, yMax = 0, uvMin = 255, uvMax = 0;
    long long whitePixels = 0, totalPixels = 0;
    int prevSeq = -1, seqGaps = 0;
    const double t0 = now_ms();
    while (frames < maxFrames) {
        size_t len = cap;
        if (sysctlbyname("debug.x1e_camera_next", buf, &len, NULL, 0) != 0) {
            if (errno == EAGAIN) { eagain++; usleep(1000); continue; }
            fprintf(stderr, "read failed: %s\n", strerror(errno));
            bad++;
            break;
        }
        if (hd->magic != X1E_CAM_LIVE_MAGIC || hd->header_bytes + hd->frame_bytes > len) { bad++; break; }
        if (prevSeq >= 0 && (int)hd->seq != prevSeq + 1) seqGaps++;
        prevSeq = (int)hd->seq;
        const uint8_t *raw = buf + hd->header_bytes;
        float mean[3];
        x1e_isp_means(raw, hd->stride, hd->width, hd->height, hd->black_level, mean);
        x1e_isp_gray_world(isp, mean, frames == 0 ? 1.0f : 0.1f);
        isp->exposure = 1.0f;
        const double a = now_ms();
        x1e_isp_process(isp, raw, hd->stride, hd->width, hd->height, ((hd->width - SW) / 2u) & ~1u,
                        ((hd->height - SH) / 2u) & ~1u, SW, SH, scratch, SW * 4u, X1E_ISP_BGRA, 0);
        const double b = now_ms();
        x1e_isp_temporal(acc, scratch, (size_t)SW * SH * 4u, frames == 0 ? 256u : 128u);
        x1e_isp_bgra_to_420v(acc, SW * 4u, yPlane, SW, uvPlane, SW, SW, SH);
        const double c = now_ms();
        if (frames > 0) { ispTotal += b - a; convTotal += c - b; }
        for (size_t i = 0; i < (size_t)SW * SH; ++i) {
            const uint8_t *p = acc + i * 4u;
            if (p[0] >= 250 && p[1] >= 250 && p[2] >= 250) whitePixels++;
            totalPixels++;
            int yv = yPlane[i];
            if (yv < yMin) yMin = yv; if (yv > yMax) yMax = yv;
        }
        for (size_t i = 0; i < (size_t)SW * (SH / 2u); ++i) {
            int v = uvPlane[i];
            if (v < uvMin) uvMin = v; if (v > uvMax) uvMax = v;
        }
        frames++;
        if (frames == 1) printf("first frame: %ux%u seq=%u sensor=%u.%02ufps shutter=%u\n",
                                hd->width, hd->height, hd->seq, hd->fps_x100 / 100u, hd->fps_x100 % 100u,
                                hd->shutter);
    }
    int v = 0;
    size_t vl = sizeof(v);
    (void)sysctlbyname("debug.x1e_camera_release", &v, &vl, NULL, 0);
    const double elapsed = (now_ms() - t0) / 1000.0;
    const int timed = frames > 1 ? frames - 1 : 1;
    printf("frames=%d seconds=%.2f fps=%.2f eagain=%d gaps=%d bad=%d\n", frames, elapsed,
           elapsed > 0 ? frames / elapsed : 0.0, eagain, seqGaps, bad);
    printf("isp_ms=%.2f 420v_conv_ms=%.2f white_pixels=%lld/%lld (%.4f%%) Y=[%d..%d] UV=[%d..%d]\n",
           ispTotal / timed, convTotal / timed, whitePixels, totalPixels,
           100.0 * (double)whitePixels / (double)(totalPixels ? totalPixels : 1), yMin, yMax, uvMin, uvMax);
    const int ok = frames > 0 && bad == 0 && whitePixels * 1000 < totalPixels && yMin >= 16 && yMax <= 235 &&
                   uvMin >= 16 && uvMax <= 240;
    printf("PROBE_RESULT: %s\n", ok ? "PASS" : "FAIL");
    free(isp); free(uvPlane); free(yPlane); free(acc); free(scratch); free(buf);
    return ok ? 0 : 1;
}
