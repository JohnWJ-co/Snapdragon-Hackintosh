// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// ca-free-wakeup=1, adapted from UniXNU NativeAdrenoMetalPlugin.mm (see LICENSE.NativeMetal).
// Changed here: every display keeps its own update times and its own refresh rate, so an external 120 Hz panel
// beside the internal 90 Hz one is not paced by the other, and a file turns the policy off while WindowServer runs.
#pragma once

#include <atomic>
#include <cstdint>
#include <initializer_list>

namespace x1e_wake {

constexpr double updaterDelay = 0.0005;   // SkyLight adds this to every answer
constexpr double idle = 1.0;              // no update for this long: keep QuartzCore's grid
constexpr double sameUpdate = 0.003;      // SkyLight's last question belongs to the update that follows it

inline bool validHz(double hz) { return hz >= 30.0 && hz <= 240.0; }

// -minimumFrameTime is the display's own shortest frame. Host ticks (24 MHz) and nanoseconds cannot be confused in this range.
inline double refreshOf(uint64_t frame, double ticksPerSecond)
{
    for (double unit : {ticksPerSecond, 1e9})
        if (frame && unit > 0.0 && validHz(unit / (double)frame)) return (double)frame / unit;
    return 0.0;
}

// QuartzCore answers "the last VBL plus a frame", so an update a little longer than a refresh is followed by one two
// refreshes later. SkyLight updates at once only when the last start is over 1.25 frames before the answer.
inline double next(double grid, double now, double start, double refresh)
{
    if (!(grid > 0.0) || !(start > 0.0) || !(refresh > 0.0) || now < start || now - start > idle) return grid;
    const double due = start + refresh - updaterDelay;
    if (now < due) return due < grid ? due : grid;
    const double ahead = start + 1.25 * refresh + 0.001;
    return now > ahead ? now : ahead;
}

inline double startOf(double now, double asked)
{
    return asked > 0.0 && now >= asked && now - asked < sameUpdate ? asked : now;
}

struct Display {
    std::atomic<uintptr_t> owner{0};
    std::atomic<double> asked{0.0}, began{0.0}, sampled{0.0}, refresh{0.0};
    std::atomic<uint64_t> frame{~0ull};   // last raw answer, logged when it changes
};

// CAWindowServerDisplay objects live as long as their display; a full table only means the grid is kept.
template <unsigned Count = 16>
struct Table {
    Display slots[Count];

    Display *find(const void *object)
    {
        const uintptr_t key = reinterpret_cast<uintptr_t>(object);
        if (!key) return nullptr;
        for (Display &slot : slots) {
            uintptr_t owner = slot.owner.load(std::memory_order_acquire);
            if (owner == key) return &slot;
            if (!owner && (slot.owner.compare_exchange_strong(owner, key, std::memory_order_acq_rel) || owner == key))
                return &slot;
        }
        return nullptr;
    }
};

}  // namespace x1e_wake

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <time.h>
#include <unistd.h>

static x1e_wake::Table<> gX1EWakeDisplays;
static std::atomic<bool> gX1EWakeOff{false};
static std::atomic<double> gX1EWakeOffSampled{0.0};

static double x1e_wake_now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }

static double x1e_wake_ticks(void)
{
    mach_timebase_info_data_t base = {};
    return mach_timebase_info(&base) == KERN_SUCCESS && base.numer ? 1e9 * base.denom / base.numer : 0.0;
}

__attribute__((constructor)) static void x1e_free_wakeup_init(void)
{
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "WindowServer") != 0 || !nm_x1e_boot_arg_set("ca-free-wakeup=1")) return;
    Class display = objc_getClass("CAWindowServerDisplay");
    static SEL wakeSel = sel_registerName("nextWakeupTime");
    static SEL rateSel = sel_registerName("minimumFrameTime");   // maximumRefreshRate is a stub in macOS 27
    static SEL beginSel = sel_registerName("beginExternalUpdate:usingSoftwareRenderer:");
    Method wake = display ? class_getInstanceMethod(display, wakeSel) : nullptr;
    Method rate = display ? class_getInstanceMethod(display, rateSel) : nullptr;
    Method begin = display ? class_getInstanceMethod(display, beginSel) : nullptr;
    const char *wakeType = wake ? method_getTypeEncoding(wake) : nullptr;
    const char *rateType = rate ? method_getTypeEncoding(rate) : nullptr;
    const char *beginType = begin ? method_getTypeEncoding(begin) : nullptr;
    if (!wakeType || wakeType[0] != 'd' || !rateType || rateType[0] != 'Q' || !beginType || beginType[0] != 'v' ||
        method_getNumberOfArguments(begin) != 4) {
        os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup skipped, CAWindowServerDisplay changed");
        return;
    }
    static auto wakeGrid = reinterpret_cast<double (*)(id, SEL)>(method_getImplementation(wake));
    static auto beginOriginal = reinterpret_cast<void (*)(id, SEL, void *, bool)>(method_getImplementation(begin));
    method_setImplementation(begin, imp_implementationWithBlock(^(id self, void *update, bool software) {
        if (x1e_wake::Display *slot = gX1EWakeDisplays.find((__bridge const void *)self))
            slot->began.store(x1e_wake::startOf(x1e_wake_now(), slot->asked.load(std::memory_order_relaxed)),
                              std::memory_order_relaxed);
        beginOriginal(self, beginSel, update, software);
    }));
    method_setImplementation(wake, imp_implementationWithBlock(^double(id self) {
        const double grid = wakeGrid(self, wakeSel);
        const double now = x1e_wake_now();
        x1e_wake::Display *slot = gX1EWakeDisplays.find((__bridge const void *)self);
        if (!slot) return grid;
        slot->asked.store(now, std::memory_order_relaxed);
        if (now - gX1EWakeOffSampled.load(std::memory_order_relaxed) > 1.0) {
            gX1EWakeOffSampled.store(now, std::memory_order_relaxed);
            gX1EWakeOff.store(access("/Library/GPUBundles/NativeAdrenoMetal.nofreewakeup", F_OK) == 0,
                              std::memory_order_relaxed);
        }
        if (now - slot->sampled.load(std::memory_order_relaxed) > 0.5) {
            slot->sampled.store(now, std::memory_order_relaxed);
            const uint64_t frame = reinterpret_cast<uint64_t (*)(id, SEL)>(objc_msgSend)(self, rateSel);
            const double refresh = x1e_wake::refreshOf(frame, x1e_wake_ticks());
            if (slot->frame.exchange(frame, std::memory_order_relaxed) != frame)
                os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup display %u frame %llu, refresh %.3f ms",
                       reinterpret_cast<unsigned (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("displayId")),
                       (unsigned long long)frame, refresh * 1e3);
            slot->refresh.store(refresh, std::memory_order_relaxed);
        }
        if (gX1EWakeOff.load(std::memory_order_relaxed)) return grid;
        return x1e_wake::next(grid, now, slot->began.load(std::memory_order_relaxed),
                              slot->refresh.load(std::memory_order_relaxed));
    }));
    os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup on");
}
#endif
