// SPDX-License-Identifier: MIT
#pragma once
#ifndef X1E_PHOTOS_XR_TRACE
#define X1E_PHOTOS_XR_TRACE 0
#endif
#if X1E_PHOTOS_XR_TRACE
#include "Policy.hpp"
#include <os/log.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace photos_trace {
// Process-local counters. Only static driver reason strings and numeric
// descriptors may be recorded, never application strings, paths or pixels.
struct Counter {
    std::atomic<const char *> name{nullptr};
    std::atomic<unsigned long long> count{0};
    std::atomic<int64_t> last{0};
};
inline Counter counters[128];
inline std::atomic<bool> dirty{false};
inline void summary() {
    if (!dirty.exchange(false)) return;
    char line[850]{};
    size_t used = 0;
    bool rejected = false;
    static os_log_t log = os_log_create("com.x1e.photos-xr", "summary");
    for (auto &c : counters) {
        const char *name = c.name.load();
        if (!name) continue;
        if (used + std::strlen(name) + 24 >= sizeof line) {
            os_log(log, "totals %{public}s", line);
            used = 0;
        }
        rejected |= !std::strcmp(name, "XR requires full clear/store");
        used += std::snprintf(line + used, sizeof line - used, "%s=%llu ", name, c.count.load());
    }
    os_log(log, "totals %{public}s%{public}s", line, rejected ? "" : "XR requires full clear/store=0");
}
inline void event(os_log_t log, const char *why, long long a=0, long long b=0, long long c=0,
                  long long d=0, long long e=0, long long f=0) {
    if (!why || !photos_policy::localXR()) return;
    if (photos_policy::permitted()) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            dispatch_async(dispatch_get_main_queue(), ^{
                // Covers quit before a layer was eligible for watchGallery().
                [[NSNotificationCenter defaultCenter] addObserverForName:@"NSApplicationWillTerminateNotification"
                    object:nil queue:nil usingBlock:^(NSNotification *) { summary(); }];
            });
        });
    }
    for (auto &slot : counters) {
        const char *name = slot.name.load();
        if (name && name != why && std::strcmp(name, why)) continue;
        if (!name && !slot.name.compare_exchange_strong(name, why) && std::strcmp(name, why)) continue;
        const auto n = slot.count.fetch_add(1) + 1;
        dirty.store(true);
        using namespace std::chrono;
        const auto now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
        auto last = slot.last.load();
        if ((last && now - last < 1000) || !slot.last.compare_exchange_strong(last, now)) return;
        os_log(log, "%{public}s n=%{public}llu v=%{public}lld,%{public}lld,%{public}lld,%{public}lld,%{public}lld,%{public}lld", why, n, a,b,c,d,e,f);
        return;
    }
}
} // namespace photos_trace
#define XR_EVENT(category, ...) do { \
    static os_log_t xrLog = os_log_create("com.x1e.photos-xr", category); \
    photos_trace::event(xrLog, __VA_ARGS__); \
} while (0)
#define XR_SUMMARY() photos_trace::summary()
#else
#define XR_EVENT(...) ((void)0)
#define XR_SUMMARY() ((void)0)
#endif
