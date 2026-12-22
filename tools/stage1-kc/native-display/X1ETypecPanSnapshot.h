/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

namespace x1e_typec
{
// X1ETypecPanSnapshotV1: param1 = uintptr_t port (including zero);
// param2 = caller-owned PanSnapshot. No pointer is returned.
struct PanSnapshot {
    uint64_t generation;
    uint16_t svid;
    uint8_t port, valid, orientation, mux, pin, hpd, ext, open;
    uint8_t reserved[6];
};
static_assert(sizeof(PanSnapshot) == 24, "PAN snapshot ABI");

struct PanPublisher {
    // All updates are serialized by the existing PMIC lock. Each reader
    // fetches the complete per-port state and generation in one acquire.
    alignas(8) uint64_t slots[3]{};

    void put(unsigned port, uint32_t bits)
    {
        if (port >= 3u)
            return;
        const uint64_t old = __atomic_load_n(&slots[port], __ATOMIC_RELAXED);
        if (uint32_t(old) == bits)
            return;
        const uint32_t gen = uint32_t(old >> 32);
        // Reserve the last epoch as invalid rather than recycle a live token.
        const uint64_t next =
            gen >= UINT32_MAX - 1u ? uint64_t(UINT32_MAX) << 32 : (uint64_t(gen + 1u) << 32) | bits;
        __atomic_store_n(&slots[port], next, __ATOMIC_RELEASE);
    }
    void invalidateAll()
    {
        for (unsigned i = 0; i < 3u; ++i)
            put(i, 0u);
    }
    void notify(unsigned port, unsigned orientation, unsigned mux, uint16_t svid, uint32_t flags,
                bool trusted)
    {
        // Only a confirmed open-CC event denotes an empty receptacle.
        const bool open = orientation == 2u && mux == 0u && flags == 0u;
        const bool connected = orientation < 2u && mux >= 1u && mux <= 4u;
        if (!trusted || flags > 0xffu || (!open && !connected)) {
            put(port, 0u);
            return;
        }
        put(port, (uint32_t(svid) << 16) | (flags << 8) | 0x80u | (mux << 2) | orientation);
    }
    bool copy(unsigned port, PanSnapshot &out) const
    {
        out = {};
        if (port >= 3u)
            return false;
        const uint64_t state = __atomic_load_n(&slots[port], __ATOMIC_ACQUIRE);
        out.port = uint8_t(port);
        out.generation = state >> 32;
        if (!(state & 0x80u))
            return false;
        out.valid = 1u;
        out.orientation = uint8_t(state & 3u);
        out.mux = uint8_t((state >> 2) & 7u);
        out.ext = uint8_t(state >> 8);
        out.svid = uint16_t(state >> 16);
        out.open = out.orientation == 2u;
        if (out.svid == 0xff01u) {
            out.pin = out.ext & 0x3fu;
            out.hpd = (out.ext >> 6) & 1u;
        }
        return true;
    }
};
} // namespace x1e_typec
