// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

// A known network can move to another primary channel after a router restart.
// Keep requested channels last, with fresh timestamps. Only extend an idle, unassociated short
// multi-network scan. Use the current regulatory snapshot, never an invented
// list of available channels. No extra scan or changes to the connected path.
static inline bool joinCoverageEligible(bool multiple, unsigned type, bool idle, unsigned coexistence,
    bool busy, unsigned count, bool alreadyCovered)
{
    return multiple && type == 1u && idle && !coexistence && !busy && !alreadyCovered && count && count <= 8u;
}
template <class Channel, size_t Size>
static inline uint32_t joinCoverage(
    uint32_t (&mhz)[Size], uint32_t count, const Channel* channels, int n, uint32_t excludedFlags)
{
    if (!channels || n <= 0 || !count || count > 8u || count >= Size)
        return count;
    // NO_IR forbids initiating radiation, not listening. Pass only center
    // frequencies to the same regulatory-aware scan path as the OS. Never
    // clear a channel flag or synthesize an active probe on a passive channel.
    const uint32_t before = count;
    for (int i = 0; i < n && count < Size && count - before < 9u; ++i) {
        const auto& ch = channels[i];
        const uint32_t f = ch.freq_mhz;
        // Bound join latency. Cover the two common non-DFS 5 GHz blocks.
        const bool low = f >= 5180u && f <= 5240u && (f - 5180u) % 20u == 0;
        const bool high = f >= 5745u && f <= 5825u && (f - 5745u) % 20u == 0;
        if ((!low && !high) || (ch.flags & excludedFlags))
            continue;
        bool seen = false;
        for (uint32_t j = 0; j < count; ++j)
            if (mhz[j] == f) {
                seen = true;
                break;
            }
        if (!seen)
            mhz[count++] = f;
    }
    // Preserve the order in each group without enlarging the kernel stack.
    // With no change, leave the original request byte-for-byte intact.
    if (count > before) {
        for (unsigned i = before; i < count; ++i) {
            const uint32_t channel = mhz[i];
            for (unsigned j = i; j > i - before; --j)
                mhz[j] = mhz[j - 1u];
            mhz[i - before] = channel;
        }
    }
    return count;
}
