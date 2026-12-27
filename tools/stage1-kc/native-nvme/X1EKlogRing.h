// SPDX-License-Identifier: MIT
// On-disk layout of the kernel log ring: a 64-byte header, then the ring body. Pure logic, also built on the host by test_klog_ring.cpp.
#pragma once

#include <stdint.h>
#include <string.h>

namespace x1eklog {

constexpr uint32_t kHdrBytes = 64;

// What the machine was doing at the last write. A boot that finds anything but kRunning lost power around a sleep.
enum State : uint32_t {
    kRunning = 0, // also what older kernels leave here
    kSleeping = 1,
    kResumed = 2,
    kEntering = 3, // the display went dark and the drivers may be going to sleep
};

struct Header {
    uint32_t seq;
    uint32_t pos; // bytes ever logged; the ring index is pos % cap
    uint32_t cap;
    uint32_t state;
    uint32_t sleeps;
    uint64_t wallSecs; // calendar time of the last write, 0 = not recorded
};

static inline void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (8u * i));
}

static inline uint32_t get32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline void encode(uint8_t *raw, const Header &h)
{
    memcpy(raw, "X1ELOG01", 8);
    put32(raw + 8, h.seq);
    put32(raw + 12, h.pos);
    put32(raw + 16, h.cap);
    put32(raw + 20, h.pos > h.cap ? 1u : 0u);
    put32(raw + 24, h.state);
    put32(raw + 28, h.sleeps);
    put32(raw + 32, static_cast<uint32_t>(h.wallSecs));
    put32(raw + 36, static_cast<uint32_t>(h.wallSecs >> 32));
}

static inline bool decode(const uint8_t *raw, uint32_t total, Header *h)
{
    if (total <= kHdrBytes || memcmp(raw, "X1ELOG01", 8) != 0) return false;
    h->seq = get32(raw + 8);
    h->pos = get32(raw + 12);
    h->cap = get32(raw + 16);
    h->state = get32(raw + 24);
    h->sleeps = get32(raw + 28);
    h->wallSecs = get32(raw + 32) | (static_cast<uint64_t>(get32(raw + 36)) << 32);
    return h->cap != 0u && h->cap <= total - kHdrBytes;
}

static inline bool worthKeeping(const Header &h) { return h.state != kRunning; }

struct Span {
    uint32_t first;
    uint32_t count;
};

// The log in order, oldest byte first, as up to two pieces of the body.
static inline unsigned orderedSpans(const Header &h, Span out[2])
{
    if (h.pos <= h.cap) {
        out[0] = {0u, h.pos};
        return h.pos ? 1u : 0u;
    }
    const uint32_t cut = h.pos % h.cap;
    out[0] = {cut, h.cap - cut};
    out[1] = {0u, cut};
    return cut ? 2u : 1u;
}

// Disk blocks that changed between two positions. Goes back `overlap` bytes: another CPU may still have been storing characters below the
// position the previous write saw. The header block is not included unless the text shares it.
static inline unsigned dirtyBlocks(uint32_t last, uint32_t cur, uint32_t cap, uint32_t overlap, uint32_t blockBytes, Span out[2])
{
    const uint32_t from = last > overlap ? last - overlap : 0u;
    const uint32_t allBlocks = (kHdrBytes + cap + blockBytes - 1u) / blockBytes;
    if (cur < last || cur - from >= cap) {
        out[0] = {0u, allBlocks};
        return 1u;
    }
    if (cur == from) return 0u;
    const uint32_t a = from % cap;
    const uint32_t b = (cur - 1u) % cap;
    const uint32_t firstBlock = (kHdrBytes + a) / blockBytes;
    const uint32_t lastBlock = (kHdrBytes + b) / blockBytes;
    if (a <= b) {
        out[0] = {firstBlock, lastBlock - firstBlock + 1u};
        return 1u;
    }
    out[0] = {firstBlock, allBlocks - firstBlock};
    out[1] = {0u, lastBlock + 1u};
    return 2u;
}

} // namespace x1eklog
