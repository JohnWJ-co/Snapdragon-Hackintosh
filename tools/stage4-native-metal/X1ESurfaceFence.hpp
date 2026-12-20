#pragma once
#include <os/os_sync_wait_on_address.h>
#include <time.h>
#include <cstdint>
#include <cstdlib>

namespace x1e_surface {
// One initially zero word owned by the command buffer. Both blocks retain it.
// A fence success may be shared once. Failure never grants retirement.
enum : uint32_t { Off, Armed, Running, Contended, Success, Failed };

inline uint32_t state(const uint32_t *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
inline void arm(uint32_t *p) {
    static const char *opt = std::getenv("X1E_FENCE_COALESCE");
    if (!opt || *opt != '0') __atomic_store_n(p, Armed, __ATOMIC_RELEASE);
}

template<class Wait>
inline int32_t wait(uint32_t *p, bool matches, uint64_t budget, Wait waitFence) {
    uint32_t seen = state(p);
    if (seen == Off || !matches || !budget) return waitFence(budget);
    if (seen == Armed && __atomic_compare_exchange_n(p, &seen, Running, false,
                                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const int32_t rc = waitFence(budget);
        if (__atomic_exchange_n(p, rc == 0 ? Success : Failed, __ATOMIC_ACQ_REL) == Contended)
            (void)os_sync_wake_by_address_any(p, sizeof(*p), OS_SYNC_WAKE_BY_ADDRESS_NONE);
        return rc;
    }
    if (seen == Running && budget >= 2000 &&
        __atomic_compare_exchange_n(p, &seen, Contended, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        // At most one bounded kernel park. Reserve at least half the original
        // budget for an independent fence wait on error, timeout or stray wake.
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t limit = budget / 2 < 8000000ULL ? budget / 2 : 8000000ULL;
        const int ret = os_sync_wait_on_address_with_timeout(p, Contended, sizeof(*p),
            OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, limit);
        seen = state(p);
        const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (ret >= 0 && seen == Success && elapsed < budget) return 0;
        return waitFence(elapsed < budget ? budget - elapsed : 1ULL);
    }
    return seen == Success ? 0 : waitFence(budget);
}
} // namespace x1e_surface
