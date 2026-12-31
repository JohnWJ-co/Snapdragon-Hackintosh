/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Timing of the CoreAudio plug-in against a model of the kernel's clock: does sound leave the speaker when the reported
 * latency says so, how much margin does the ring keep, and does recorded sound keep its time?
 *
 * On a Mac:  clang -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror test_hal_timing.c -o t \
 *              -framework CoreAudio -framework CoreFoundation -framework IOKit && ./t
 */
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
static uint64_t gNow;
static uint64_t testNow(void) { return gNow; }
#define mach_absolute_time testNow
#include "hal/X1EAudioPlugIn.c"
#undef mach_absolute_time

enum { kTicks = 500, kBuffer = 512, kQueued = 4 * X1E_AUDIO_PERIOD_FRAMES }; /* 24 MHz clock; kInFlight periods */
static const uint64_t kAnchor = 77777777;
static int gBad;
#define kDriver ((AudioServerPlugInDriverRef)&gInterfacePtr)
#define CHECK(cond, ...) do { if (!(cond)) { gBad++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static UInt32 get(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
    UInt32 v = 0, n = 0;
    CHECK(gInterface.GetPropertyData(kDriver, kDevice, 0, &a, 0, NULL, sizeof v, &n, &v) == 0 && n == sizeof v, "property");
    return v;
}
static double hostOf(double sample) { /* CoreAudio's view of when a sample is due */
    Float64 s = 0; UInt64 h = 0, seed = 0;
    CHECK(gInterface.GetZeroTimeStamp(kDriver, kDevice, 0, &s, &h, &seed) == 0, "zero time stamp");
    CHECK(h <= gNow && gNow - h < (uint64_t)kTicks * X1E_AUDIO_RING_FRAMES, "zero time stamp is not the latest one");
    return (double)h + (sample - s) * kTicks;
}
static double kernelHost(double frame) { return (double)kAnchor + frame * kTicks; }
static int16_t mark(uint64_t frame) { return (int16_t)(1 + frame % 9973); }

static void output(uint64_t start) {
    const UInt32 lat = get(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
    const UInt32 safety = get(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
    memset(gOut, 0, X1E_AUDIO_RING_FRAMES * 4u);
    gNow = start;
    CHECK(StartIO(NULL, kDevice, 0) == 0, "start");
    const double ahead = safety + kBuffer;
    uint64_t t = (uint64_t)(((double)gNow - hostOf(0)) / kTicks + ahead) + 1u, played = t, lost = 0;
    double margin = 1e18, early = 0, player = 0;
    static Float32 buf[2 * kBuffer];
    for (int cycle = 0; cycle < 700; ++cycle, t += kBuffer) { /* 7.5 s: the ring wraps five times */
        gNow = (uint64_t)(hostOf((double)t) - ahead * kTicks) + 1u;
        for (; kernelHost((double)played) - (double)kQueued * kTicks <= (double)gNow; ++played) { /* kernel reads, then clears */
            int16_t *f = gOut + 2u * (played % X1E_AUDIO_RING_FRAMES);
            if (f[0] != mark(played) || f[1] != -mark(played)) lost++;
            f[0] = f[1] = 0;
        }
        for (UInt32 i = 0; i < kBuffer; ++i) { buf[2 * i] = mark(t + i) / 32767.0f; buf[2 * i + 1] = -buf[2 * i]; }
        AudioServerPlugInIOCycleInfo info; memset(&info, 0, sizeof info);
        info.mOutputTime.mSampleTime = (Float64)t;
        DoIOOperation(NULL, kDevice, kOutStream, 0, kAudioServerPlugInIOOperationWriteMix, kBuffer, &info, buf, NULL);
        const double left = (kernelHost((double)t) - (double)kQueued * kTicks - (double)gNow) / 24000.0;
        if (left < margin) margin = left;
        early = (hostOf((double)t) + (double)lat * kTicks - kernelHost((double)t + X1E_AUDIO_PERIOD_FRAMES)) / 24000.0;
        player = early + (safety + kBuffer) / 48.0; /* mpv and others also add the safety offset and the buffer */
    }
    StopIO(NULL, kDevice, 0);
    printf("output: latency %u safety %u | sound early by %.1f ms (latency only), %.1f ms (all three) | margin %.1f ms | lost %llu\n",
           lat, safety, early, player, margin, (unsigned long long)lost);
    CHECK(fabs(early) < 1.0, "reported output latency is off by %.1f ms", early);
    CHECK(player < 40.0, "a player that adds the safety offset is off by %.1f ms", player);
    CHECK(margin >= 80.0, "only %.1f ms before the kernel reads", margin);
    CHECK(lost == 0, "%llu frames played wrong", (unsigned long long)lost);
}

static void input(uint64_t start) {
    const UInt32 lat = get(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput);
    const UInt32 safety = get(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput);
    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
    diag->in_misses = 0;
    gNow = start;
    CHECK(StartIO(NULL, kDevice, 0) == 0, "start");
    uint64_t captured = (gNow - kAnchor) / kTicks, wrong = 0;
    const uint64_t first = captured;
    uint64_t t = (uint64_t)(((double)gNow - hostOf(0)) / kTicks) + 1u;
    double worst = 0;
    static Float32 buf[2 * kBuffer];
    for (int cycle = 0; cycle < 700; ++cycle, t += kBuffer) {
        gNow = (uint64_t)(hostOf((double)t + kBuffer) + (double)safety * kTicks) + 1u;
        while (kernelHost((double)captured + X1E_AUDIO_PERIOD_FRAMES) <= (double)gNow) /* whole periods arrive when they end */
            for (UInt32 i = 0; i < X1E_AUDIO_PERIOD_FRAMES; ++i, ++captured) {
                gIn[2u * (captured % X1E_AUDIO_RING_FRAMES)] = mark(captured);
                gIn[2u * (captured % X1E_AUDIO_RING_FRAMES) + 1u] = (int16_t)-mark(captured);
            }
        gControl->in_written = captured;
        AudioServerPlugInIOCycleInfo info; memset(&info, 0, sizeof info);
        info.mInputTime.mSampleTime = (Float64)t;
        DoIOOperation(NULL, kDevice, kInStream, 0, kAudioServerPlugInIOOperationReadInput, kBuffer, &info, buf, NULL);
        for (UInt32 i = 0; i < kBuffer; ++i) {
            const uint64_t due = (uint64_t)llround((hostOf((double)(t + i)) - (double)kAnchor) / kTicks);
            if (due < first) continue; /* before recording began */
            if (lrintf(buf[2 * i] * 32768.0f) != mark(due) || lrintf(buf[2 * i + 1] * 32768.0f) != -mark(due)) wrong++;
        }
        worst = lat / 48.0;
    }
    StopIO(NULL, kDevice, 0);
    printf("input: latency %u safety %u | %.1f ms claimed | misses %u wrong %llu\n", lat, safety, worst, diag->in_misses,
           (unsigned long long)wrong);
    CHECK(worst <= 20.0, "claims %.1f ms of input latency", worst);
    CHECK(diag->in_misses == 0 && wrong == 0, "recording: %u misses, %llu wrong frames", diag->in_misses, (unsigned long long)wrong);
}

int main(void) {
    gControl = calloc(1, 4096);
    gOut = calloc(X1E_AUDIO_RING_FRAMES, 4);
    gIn = calloc(X1E_AUDIO_RING_FRAMES, 4);
    gControl->lead_frames = 12u * X1E_AUDIO_PERIOD_FRAMES;
    gControl->out_anchor_host = gControl->in_anchor_host = kAnchor;
    gHostTicksPerFrame = kTicks;
    gVolume = 1.0f;
    const uint64_t at[] = {kAnchor + 24000000ull * 3, kAnchor + 24000000ull * 3600 * 30 + 12345};
    for (unsigned i = 0; i < 2; ++i) { output(at[i]); input(at[i]); }
    puts(gBad ? "FAILED" : "ok");
    return gBad != 0;
}
