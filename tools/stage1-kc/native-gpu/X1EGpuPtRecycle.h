// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "X1EGpuPageTable.h"

namespace x1e_gpu_pt {

// TTBR0 only. All calls are serialized by ptLock. Base::used remains the
// physical-index high water mark. Never compact the arena or move live pages.
template <class Base, uint32_t Capacity>
struct ClientArena : Base {
    static_assert(Capacity > 1 && Capacity <= 65535, "invalid PT arena size");
    uint16_t *idle = nullptr;
    uint32_t *owner = nullptr;
    uint32_t count = 0;

    uint32_t inUse() const { return this->used - count; }

    int allocPage()
    {
        if (!count) return Base::allocPage();
        // Empty at detach, unreachable until acknowledged, never used as scratch.
        return idle[--count];
    }

    void unmapRange(uint64_t va, uint64_t bytes)
    {
        x1e_gpu_pt::unmapRange(*this, va, bytes);
    }

    // Mirror mapRange's physical runs only near exhaustion. An existing L3
    // costs nothing, a block overwrite needs a split, and a fresh aligned
    // full block costs no L3. Count each slot just once across short runs.
    template <class Segments>
    bool demand(Segments &segs, uint64_t va, uint64_t bytes, bool allow2m,
                uint32_t &need)
    {
        uint64_t *l1 = this->pageVa(0);
        uint64_t *l2 = nullptr;
        uint32_t last1 = UINT32_MAX, last2 = UINT32_MAX;
        need = 0;
        for (uint64_t off = 0; off < bytes;) {
            uint64_t pa = 0, len = 0;
            if (!segs.nextSegment(off, &pa, &len) || !pa || (pa & kPageMask) || len < kPageSize)
                return false;
            len &= ~kPageMask;
            if (len > bytes - off) len = bytes - off;
            while (len) {
                const uint64_t cur = va + off;
                const uint32_t i1 = static_cast<uint32_t>(cur >> 30);
                const uint32_t i2 = static_cast<uint32_t>((cur >> 21) & 511u);
                if (i1 != last1) {
                    last1 = i1;
                    last2 = UINT32_MAX;
                    l2 = nullptr;
                    if (l1[i1]) {
                        const int page = this->findPageByPhys(l1[i1] & kAddrMask48);
                        if ((l1[i1] & 3u) != 3u || page <= 0) return false;
                        l2 = this->pageVa(page);
                    } else {
                        ++need;
                    }
                }
                if (i2 != last2) {
                    last2 = i2;
                    const uint64_t e = l2 ? l2[i2] : 0;
                    const bool block = !e && allow2m && !((cur | pa) & kBlockMask)
                                       && len >= kBlockSize;
                    if (!block && (e & 3u) != 3u) ++need;
                }
                uint64_t step = kBlockSize - (cur & kBlockMask);
                if (step > len) step = len;
                off += step;
                pa += step;
                len -= step;
            }
        }
        return true;
    }

    // Scan before changing any descriptor. Only the canonical table entries
    // emitted by mapRange are accepted. Reject aliases, unknown table pages
    // and references to the root or the free stack.
    int claim(uint64_t entry)
    {
        const int p = this->findPageByPhys(entry & kAddrMask48);
        if (p <= 0 || entry != (this->pagePhysAt(p) | 3ULL) || owner[p])
            return -1;
        owner[p] = UINT32_MAX;
        return p;
    }

    template <class Segments, class SyncAll>
    bool prepare(Segments &segs, uint64_t va, uint64_t bytes,
                 bool allow2m, SyncAll syncAll)
    {
        if (!idle || !owner || !bytes || ((va | bytes) & kPageMask) || va >= (1ULL << 39) ||
            bytes > (1ULL << 39) - va || !this->used || this->used > Capacity ||
            count >= this->used)
            return false;
        const uint64_t last = va + bytes - 1;
        const uint64_t firstSlot = va >> 21, lastSlot = last >> 21;
        const uint32_t available = Capacity - inUse();
        if (lastSlot - firstSlot + (last >> 30) - (va >> 30) + 2 <= available)
            return true;
        uint32_t need = 0;
        if (!demand(segs, va, bytes, allow2m, need)) return false;
        if (need <= available) return true;
        if (need >= Capacity) return false;

        for (uint32_t p = 0; p < this->used; ++p) owner[p] = 0;
        for (uint32_t k = 0; k < count; ++k) owner[idle[k]] = UINT32_MAX;
        uint32_t end = count;
        uint64_t *l1 = this->pageVa(0);
        for (uint32_t i = 0; i < 512; ++i) {
            if (!l1[i]) continue;
            const int parent = claim(l1[i]);
            if (parent < 0) return false;
            uint64_t *l2 = this->pageVa(parent);
            for (uint32_t j = 0; j < 512; ++j) {
                if (!l2[j] || (l2[j] & 3u) == 1u) continue; // never detach a block
                const int page = claim(l2[j]);
                if (page < 0) return false;
                const uint32_t slot = i * 512u + j;
                if (slot >= firstSlot && slot <= lastSlot) continue;
                const uint64_t *l3 = this->pageVa(page);
                uint32_t n = 0;
                while (n < 512 && l3[n] == 0) ++n;
                if (n != 512) continue;
                owner[page] = static_cast<uint32_t>(parent) * 512u + j;
                idle[end++] = static_cast<uint16_t>(page);
            }
        }
        if (end - count < need - available) return false;

        // A pending deferred unmap may still have cached walks. Keep its MD
        // pinned. Only a full CB0 TLBI + completed sync authorizes reuse.
        for (uint32_t k = count; k < end; ++k) {
            const uint32_t pos = owner[idle[k]];
            this->pageVa(pos >> 9)[pos & 511u] = 0;
        }
        this->dsbSy();
        if (!syncAll()) {
            // The identical, still-empty child may still be cached. No new
            // translation or page ownership was published on this path.
            for (uint32_t k = count; k < end; ++k) {
                const int page = idle[k];
                const uint32_t pos = owner[page];
                this->pageVa(pos >> 9)[pos & 511u] = this->pagePhysAt(page) | 3ULL;
            }
            this->dsbSy();
            return false;
        }
        this->dsbSy();
        count = end;
        return true;
    }
};

} // namespace x1e_gpu_pt
