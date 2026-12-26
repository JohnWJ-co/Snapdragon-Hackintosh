#pragma once
#include <stdint.h>

namespace x1e_audio {

struct AudioProbes {
    uint64_t toneUntil = 0;
    uint64_t micUntil = 0;

    uint32_t demand(uint64_t now, uint32_t request, uint32_t hal)
    {
        if (request & 4u) {
            toneUntil = micUntil = 0;
            return 0;
        }
        if (request & 1u)
            toneUntil = now + 400;
        if (request & 2u)
            micUntil = now + 600;
        return hal | (now < toneUntil ? 1u : 0u) | (now < micUntil ? 2u : 0u);
    }
};

template <uint32_t Slots>
struct AudioPeriods {
    uint32_t tokens[Slots]{};
    uint32_t pending = 0;
    uint32_t count = 0;

    bool available(uint32_t token) const
    {
        return !(pending & (1u << (token % Slots)));
    }

    void submit(uint32_t token)
    {
        tokens[token % Slots] = token;
        pending |= 1u << (token % Slots);
        ++count;
    }

    bool finish(uint32_t token)
    {
        if (available(token) || tokens[token % Slots] != token)
            return false;
        pending &= ~(1u << (token % Slots));
        --count;
        return true;
    }
};


struct AudioClientRefcount {
    // Idempotently close one HAL client instance (guarded by per-client `closed` flag)
    // and atomically decrement `clients` without underflow. Clears `want` and returns
    // true only when this call transitions the active client count to zero.
    static inline bool releaseClient(volatile uint32_t &closed,
                                     volatile uint32_t &clients,
                                     volatile uint32_t &want)
    {
        if (__atomic_exchange_n(&closed, 1u, __ATOMIC_ACQ_REL) != 0u)
            return false;
        uint32_t cur = __atomic_load_n(&clients, __ATOMIC_ACQUIRE);
        uint32_t rem = 0u;
        while (cur > 0u) {
            const uint32_t next = cur - 1u;
            if (__atomic_compare_exchange_n(&clients, &cur, next,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                rem = next;
                break;
            }
        }
        if (rem == 0u) {
            __atomic_store_n(&want, 0u, __ATOMIC_RELEASE);
            return true;
        }
        return false;
    }
};

}
