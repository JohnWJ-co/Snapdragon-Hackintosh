/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EDecSlots.h — where the buffers of a decoder session go in the address space of the video engine. A session takes what its
 * pictures need, in several stretches if the others leave no single gap, so that how many fit depends on their size and not on the
 * order they were opened in: four of 4K HEVC in 8 bits, three of 4K AV1, or eight of 1080p, paused ones included.
 */
#pragma once

#include <stdint.h>

namespace x1e_vpu33 {

static constexpr uint32_t kDecWindows     = 2u;
static constexpr uint32_t kMaxDecSessions = 8u;                  /* the firmware takes 16 (Linux iris, max_session_count) */
static constexpr uint32_t kDecSpans       = 6u;
static constexpr uint32_t kDecWinBase[kDecWindows] = { 0x40000000u, 0xAA000000u };
static constexpr uint32_t kDecWinEnd[kDecWindows]  = { 0x7E000000u, 0xE0000000u }; /* 992 MiB + 864 MiB */

struct DecSpan {
    uint32_t base = 0u, end = 0u, cur = 0u;                      /* given out up to cur */
};

struct DecPiece {
    uint32_t bytes, count;
};

struct DecRoom {
    DecSpan  span[kDecSpans]{};
    uint32_t count = 0u;

    /* The address of the next buffer, 0 if it does not fit. */
    uint32_t take(uint32_t bytes)
    {
        for (uint32_t i = 0; bytes && i < count; ++i) {
            DecSpan &s = span[i];
            if (s.end - s.cur < bytes) continue;
            s.cur += bytes;
            return s.cur - bytes;
        }
        return 0u;
    }
};

/* The first gap of that many bytes between the spans in use, 0 if there is none. Closed sessions whose DMA is still pinned count as
 * in use. */
static inline uint32_t decFindRoom(const DecSpan *used, uint32_t count, uint32_t bytes)
{
    for (uint32_t w = 0; bytes && w < kDecWindows; ++w) {
        uint64_t at = kDecWinBase[w];
        for (uint32_t i = 0; i < count && at + bytes <= kDecWinEnd[w];) {
            if (used[i].base < at + bytes && at < used[i].end) {
                at = used[i].end;
                i = 0;
            } else {
                ++i;
            }
        }
        if (at + bytes <= kDecWinEnd[w]) return static_cast<uint32_t>(at);
    }
    return 0u;
}

/* Only the last span grows. A later take() then finds each buffer where decReserve() put it. */
static inline bool decGrow(DecRoom &room, const DecSpan *others, uint32_t count, uint32_t bytes)
{
    DecSpan used[(kMaxDecSessions + 1u) * kDecSpans];
    uint32_t n = 0;
    for (uint32_t i = 0; i < count && n < kMaxDecSessions * kDecSpans; ++i) used[n++] = others[i];
    for (uint32_t i = 0; i < room.count; ++i) used[n++] = room.span[i];
    if (room.count) {
        DecSpan &last = room.span[room.count - 1u];
        const uint64_t end = static_cast<uint64_t>(last.cur) + bytes;
        bool fits = false;
        for (uint32_t w = 0; w < kDecWindows; ++w) fits |= last.base >= kDecWinBase[w] && end <= kDecWinEnd[w];
        for (uint32_t i = 0; fits && i < n; ++i) fits = !(used[i].base < end && last.end < used[i].end);
        if (fits) {
            last.end = static_cast<uint32_t>(end);
            return true;
        }
    }
    const uint32_t at = room.count < kDecSpans ? decFindRoom(used, n, bytes) : 0u;
    if (!at) return false;
    room.span[room.count].base = room.span[room.count].cur = at;
    room.span[room.count].end = at + bytes;
    ++room.count;
    return true;
}

/* Makes sure that these buffers can be taken in this order. If not, the room stays as it was. */
static inline bool decReserve(DecRoom &room, const DecSpan *others, uint32_t count, const DecPiece *piece, uint32_t pieces, bool grow)
{
    DecRoom r = room;
    for (uint32_t i = 0; i < pieces; ++i) {
        for (uint32_t k = 0; piece[i].bytes && k < piece[i].count; ++k) {
            if (r.take(piece[i].bytes)) continue;
            if (!grow || !decGrow(r, others, count, piece[i].bytes) || !r.take(piece[i].bytes)) return false;
        }
    }
    for (uint32_t i = 0; i < r.count; ++i) r.span[i].cur = i < room.count ? room.span[i].cur : r.span[i].base;
    room = r;
    return true;
}

} /* namespace x1e_vpu33 */
